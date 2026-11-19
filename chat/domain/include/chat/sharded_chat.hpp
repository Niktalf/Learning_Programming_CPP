#pragma once

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "chat/chat_store.hpp"
#include "chat/clock.hpp"
#include "chat/message_ids.hpp"
#include "chat/user.hpp"

namespace chat {

// Этап 11: чат из N независимых шардов комнат и одного реестра ников.
//
// Шард — хранилище прошлых этапов (BasicChatStore) со своим мьютексом; в нём
// только комнаты. Комната живёт ровно в одном шарде, номер шарда — по хешу
// имени комнаты. Операция в одной комнате захватывает один шард, и потоки,
// которые пишут в разные комнаты, друг другу не мешают.
//
// Реестр ников — отдельно, под своим мьютексом, и общий для всех комнат.
// Он мог бы стать узким местом: каждая команда, которой нужен пользователь
// по нику, прошла бы через один мьютекс. Поэтому горячий путь — /msg и
// чтение истории — реестра не касается вовсе: сессия держит своего
// пользователя (Session::user), и шард получает его готовым. Реестр нужен
// входу, выходу, /nick и поиску чужого ника (/kick, /whois). Замер,
// который это подтверждает, — docs/benchmarks.md.
//
// Шаблон — Monitor Object (POSA2): до шарда не дотянуться иначе, как через
// with_room, with_rooms или for_each_shard — под его мьютексом. Решает:
// вызывающий не может забыть замок или взять не тот. Платит: всё, что
// делается внутри, делается под замком, и правило «под замком только
// память» соблюдает вызывающий (docs/concurrency.md).
//
// Порядок захвата: шард → реестр → пользователь; шарды между собой — по
// возрастанию номера. Обратного нет нигде.
template <HistoryItem M, class Mutex = std::mutex>
class BasicShardedChat {
public:
    using Store = BasicChatStore<M>;

    // Шарды и реестр приходят готовыми (make_server). Часы — для номеров
    // сообщений и отметок активности.
    BasicShardedChat(std::vector<Store> shards, Store registry)
        : own_registry_(std::move(registry)), ids_(own_registry_->clock()) {
        if (shards.empty()) {
            throw std::invalid_argument("sharded chat needs at least one shard");
        }
        slots_.reserve(shards.size());
        for (Store& shard : shards) {
            slots_.push_back(std::make_unique<Slot>(std::move(shard)));
        }
    }

    // Одно хранилище — для тестов и примеров прошлых этапов: оно и
    // единственный шард, и реестр ников, под одним мьютексом. Так ведёт
    // себя чат до этапа 11 — всё под одним замком; это и базовая линия
    // замера. Пользователи, уже зарегистрированные в хранилище, остаются в
    // нём.
    explicit BasicShardedChat(Store single) : ids_(single.message_ids()) {
        slots_.push_back(std::make_unique<Slot>(std::move(single)));
    }
    BasicShardedChat() : BasicShardedChat(Store()) {}

    // Вернуть единственное хранилище — тому, кто его одолжил (execute для
    // тестов прошлых этапов).
    // Нумерация сообщений возвращается вместе с хранилищем: следующий
    // одолживший продолжит её, а не начнёт с единицы.
    [[nodiscard]] Store release_single() && {
        slots_.front()->shard.message_ids() = ids_;
        return std::move(slots_.front()->shard);
    }

    BasicShardedChat(const BasicShardedChat&) = delete;
    BasicShardedChat& operator=(const BasicShardedChat&) = delete;

    [[nodiscard]] std::size_t shard_count() const noexcept { return slots_.size(); }
    [[nodiscard]] const IClock& clock() const noexcept { return slots_.front()->shard.clock(); }
    [[nodiscard]] std::string_view engine_name() const noexcept { return slots_.front()->shard.engine_name(); }

    // Номер шарда комнаты. Хеш перемешивается умножением на 2^64/φ и
    // берутся старшие биты (фибоначчиево хеширование): без перемешивания
    // номер шарда и номер корзины внутри шарда считались бы из одних и тех же
    // младших битов одного хеша, и таблица шарда заполнялась бы на N-ю часть.
    [[nodiscard]] std::size_t shard_of(std::string_view room) const noexcept {
        const std::uint64_t mixed = static_cast<std::uint64_t>(std::hash<std::string_view>{}(room)) *
                                    0x9E3779B97F4A7C15ULL;
        return static_cast<std::size_t>((mixed >> 32) % slots_.size());
    }

    // Операция в одной комнате: захватить её шард, fn(шард), отпустить.
    template <class F>
    decltype(auto) with_room(std::string_view room, F&& fn) {
        Slot& slot = *slots_[shard_of(room)];
        const std::lock_guard lock(slot.mutex);
        return std::invoke(std::forward<F>(fn), slot.shard);
    }

    // Чтение в одной комнате. С std::shared_mutex — разделяемый захват:
    // читатели истории одной комнаты не ждут друг друга (звёздочка).
    template <class F>
    decltype(auto) with_room_shared(std::string_view room, F&& fn) const {
        const Slot& slot = *slots_[shard_of(room)];
        if constexpr (requires { slot.mutex.lock_shared(); }) {
            const std::shared_lock lock(slot.mutex);
            return std::invoke(std::forward<F>(fn), std::as_const(slot.shard));
        } else {
            const std::lock_guard lock(slot.mutex);
            return std::invoke(std::forward<F>(fn), std::as_const(slot.shard));
        }
    }

    // Шарды, захваченные рассылкой в несколько комнат. Шард — только среди
    // захваченных.
    class Locked {
    public:
        [[nodiscard]] Store& shard_for(std::string_view room) {
            const std::size_t index = owner_->shard_of(room);
            const auto it = std::ranges::lower_bound(indices_, index);
            if (it == indices_.end() || *it != index) {
                throw std::logic_error("shard of room '" + std::string(room) + "' is not locked");
            }
            return owner_->slots_[index]->shard;
        }
        [[nodiscard]] std::span<const std::size_t> indices() const noexcept { return indices_; }
        [[nodiscard]] Store& shard(std::size_t index) { return owner_->slots_[index]->shard; }

    private:
        friend class BasicShardedChat;
        Locked(BasicShardedChat& owner, std::vector<std::size_t> indices)
            : owner_(&owner), indices_(std::move(indices)) {}
        BasicShardedChat* owner_;
        std::vector<std::size_t> indices_;
    };

    // Рассылка в несколько комнат: захватить все их шарды, fn(Locked&),
    // отпустить.
    //
    // Порядок захвата — по возрастанию номера шарда, а не в порядке
    // перечисления комнат. При порядке перечисления /msg #a,#b в одном потоке
    // и /msg #b,#a в другом захватывают те же два мьютекса встречно, и оба
    // ждут вечно (тест Deadlock.*). Единый порядок делает цикл ожидания
    // невозможным: кто держит шард 3, ждёт только шарды с номером больше 3.
    //
    // Номера — без повторов: две комнаты в одном шарде — обычное дело, и
    // второй захват того же std::mutex в том же потоке — неопределённое
    // поведение. std::scoped_lock(m, m) — та же ошибка, и к тому же он
    // принимает мьютексы списком на этапе компиляции, а у рассылки их
    // столько, сколько разных шардов у её комнат.
    template <class F>
    decltype(auto) with_rooms(std::span<const std::string_view> rooms, F&& fn) {
        std::vector<std::size_t> indices;
        indices.reserve(rooms.size());
        for (const std::string_view room : rooms) {
            indices.push_back(shard_of(room));
        }
        std::ranges::sort(indices);
        const auto [first, last] = std::ranges::unique(indices);
        indices.erase(first, last);

        std::vector<std::unique_lock<Mutex>> locks;
        locks.reserve(indices.size());
        for (const std::size_t index : indices) {
            locks.emplace_back(slots_[index]->mutex);
        }
        Locked locked(*this, std::move(indices));
        return std::invoke(std::forward<F>(fn), locked);
    }

    // Обход всех шардов по одному: захватить, fn(номер, шард), отпустить.
    // Не снимок: пока обход дошёл до шарда 9, шард 2 уже мог измениться.
    template <class F>
    void for_each_shard(F&& fn) {
        for (std::size_t i = 0; i < slots_.size(); ++i) {
            const std::lock_guard lock(slots_[i]->mutex);
            std::invoke(fn, i, slots_[i]->shard);
        }
    }

    template <class F>
    void for_each_shard(F&& fn) const {
        for (std::size_t i = 0; i < slots_.size(); ++i) {
            const std::lock_guard lock(slots_[i]->mutex);
            std::invoke(fn, i, std::as_const(slots_[i]->shard));
        }
    }

    // Реестр ников: fn(хранилище-реестр) под мьютексом реестра. С одним
    // хранилищем реестр — оно же, под мьютексом единственного шарда. Поэтому
    // реестр не трогают изнутри with_room: с одним хранилищем это был бы
    // второй захват того же мьютекса. Обработчики команд сначала находят
    // пользователя, потом входят в комнату.
    template <class F>
    decltype(auto) with_registry(F&& fn) {
        if (!own_registry_) {
            const std::lock_guard lock(slots_.front()->mutex);
            return std::invoke(std::forward<F>(fn), slots_.front()->shard);
        }
        const std::lock_guard lock(registry_mutex_);
        return std::invoke(std::forward<F>(fn), *own_registry_);
    }

    template <class F>
    decltype(auto) with_registry(F&& fn) const {
        if (!own_registry_) {
            const std::lock_guard lock(slots_.front()->mutex);
            return std::invoke(std::forward<F>(fn), std::as_const(slots_.front()->shard));
        }
        const std::lock_guard lock(registry_mutex_);
        return std::invoke(std::forward<F>(fn), std::as_const(*own_registry_));
    }

    // Отдельный ли реестр. С одним хранилищем — нет, и пользователи, их
    // события и комнаты — в одном месте.
    [[nodiscard]] bool has_own_registry() const noexcept { return own_registry_.has_value(); }

    [[nodiscard]] std::shared_ptr<User> find_user(std::string_view nick) const {
        return with_registry([&](const Store& registry) { return registry.find_user(nick); });
    }

    [[nodiscard]] std::size_t user_count() const {
        return with_registry([](const Store& registry) { return registry.user_count(); });
    }

    // Номер сообщения — общий на весь чат, а шардов много. Поэтому источник
    // номеров один и под своим мьютексом: рассылка в #a и #b — одно
    // сообщение с одним номером, и номера по всему чату не повторяются. На
    // этапе 12 здесь будет атомарный счётчик.
    [[nodiscard]] MessageId next_message_id(std::string author) {
        const std::lock_guard lock(ids_mutex_);
        return ids_.next(std::move(author));
    }

    // --- Сводки — для тестов и консоли; каждая под своим замком. ---------

    [[nodiscard]] std::size_t history_capacity() const noexcept { return slots_.front()->shard.history_capacity(); }

    // Сколько сообщений в истории комнаты; комнаты нет — пусто.
    [[nodiscard]] std::optional<std::size_t> history_size(std::string_view room) const {
        return with_room_shared(room, [&](const Store& shard) -> std::optional<std::size_t> {
            const auto history = shard.history(room);
            return history ? std::optional<std::size_t>(history->get().size()) : std::nullopt;
        });
    }

    [[nodiscard]] std::optional<std::chrono::steady_clock::duration> idle_time(std::string_view nick) const {
        return with_registry([&](const Store& registry) { return registry.idle_time(nick); });
    }

    // Есть ли неотданные события хоть в одном шарде или в реестре.
    [[nodiscard]] bool has_events() const {
        bool any = false;
        for_each_shard([&](std::size_t, const Store& shard) { any = any || shard.has_events(); });
        return any || with_registry([](const Store& registry) { return registry.has_events(); });
    }

    [[nodiscard]] std::size_t room_count() const {
        std::size_t total = 0;
        for_each_shard([&](std::size_t, const Store& shard) { total += shard.room_count(); });
        return total;
    }

    template <class N>
    [[nodiscard]] bool contains(const N& room) const {
        return with_room_shared(std::string_view(room), [&](const Store& shard) { return shard.contains(room); });
    }

    // Запись событий — в шардах и в реестре. До того, как чатом начали
    // пользоваться потоки (конструктор Server).
    void record_events(bool on) {
        for_each_shard([on](std::size_t, Store& shard) { shard.record_events(on); });
        if (own_registry_) {
            own_registry_->record_events(on);
        }
    }

private:
    struct Slot {
        explicit Slot(Store s) : shard(std::move(s)) {}
        mutable Mutex mutex;
        Store shard;
    };

    mutable std::mutex registry_mutex_;
    std::optional<Store> own_registry_;   // пусто — реестр в единственном шарде
    std::mutex ids_mutex_;
    MessageIdSource ids_;
    std::vector<std::unique_ptr<Slot>> slots_;
};

using ShardedChat = BasicShardedChat<MessagePtr>;

}  // namespace chat
