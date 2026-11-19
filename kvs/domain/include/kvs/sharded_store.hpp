#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include "kvs/clock.hpp"
#include "kvs/store.hpp"

namespace kvs {

// Этап 11: хранилище из N независимых шардов.
//
// Шард — обычное хранилище прошлых этапов (BasicStore) и свой мьютекс. Ключ
// живёт ровно в одном шарде, номер шарда — по хешу ключа. Операция с одним
// ключом захватывает один шард, и потоки, работающие с разными шардами,
// друг другу не мешают. На одном общем мьютексе (один шард) они шли бы
// строго по очереди — сравнение в docs/benchmarks.md.
//
// Шаблон — Monitor Object (POSA2): объект сам синхронизирует доступ к своему
// состоянию, и снаружи до шарда не дотянуться иначе, как через with_key или
// with_keys — под захваченным мьютексом. Решает: вызывающий не может забыть
// взять замок или взять не тот. Платит: всё, что делается внутри with_key,
// делается под замком, — и что туда попадёт, решает вызывающий. Поэтому
// правило «под замком только память» (никакого файла, никакого брокера)
// записано здесь и проверяется в Server (docs/concurrency.md).
//
// Mutex — параметр ради звёздочки этапа: с std::shared_mutex чтения
// (with_key_shared) идут параллельно. Сервер использует std::mutex; почему —
// в docs/benchmarks.md.
template <StorableValue V, class Mutex = std::mutex>
class BasicShardedStore {
public:
    using Shard = BasicStore<V>;

    // Шарды приходят готовыми: движок, предел и часы у каждого свои, и
    // собирает их точка сборки (make_server). Число шардов — сколько
    // передано; пустой набор — ошибка программиста.
    explicit BasicShardedStore(std::vector<Shard> shards) {
        if (shards.empty()) {
            throw std::invalid_argument("sharded store needs at least one shard");
        }
        slots_.reserve(shards.size());
        for (Shard& shard : shards) {
            slots_.push_back(std::make_unique<Slot>(std::move(shard)));
        }
    }

    // Один шард — то же самое, что одно хранилище под одним общим
    // мьютексом. Так устроены тесты прошлых этапов и «базовая линия» замера.
    explicit BasicShardedStore(Shard single) : BasicShardedStore(one(std::move(single))) {}
    BasicShardedStore() : BasicShardedStore(Shard()) {}

    // Мьютекс не перемещается, поэтому шарды лежат по указателям, и само
    // хранилище перемещается передачей вектора. Перемещать его можно, только
    // пока им не пользуется ни один поток, — так же, как любой объект.
    BasicShardedStore(BasicShardedStore&&) noexcept = default;
    BasicShardedStore& operator=(BasicShardedStore&&) noexcept = default;
    BasicShardedStore(const BasicShardedStore&) = delete;
    BasicShardedStore& operator=(const BasicShardedStore&) = delete;
    ~BasicShardedStore() = default;

    [[nodiscard]] std::size_t shard_count() const noexcept { return slots_.size(); }

    // Номер шарда ключа. Хеш перемешивается умножением на 2^64/φ и берутся
    // старшие биты (фибоначчиево хеширование). Без перемешивания номер шарда
    // и номер корзины внутри шарда считались бы из одних и тех же младших
    // битов одного и того же хеша: в шарде 3 из 16 оказались бы только ключи
    // с хешем ≡ 3 по модулю 16, и в таблице шарда с числом корзин, кратным
    // 16, заняты были бы лишь корзины 3, 19, 35… — шестнадцатая часть.
    [[nodiscard]] std::size_t shard_of(std::string_view key) const noexcept {
        const std::uint64_t mixed = static_cast<std::uint64_t>(std::hash<std::string_view>{}(key)) *
                                    0x9E3779B97F4A7C15ULL;
        return static_cast<std::size_t>((mixed >> 32) % slots_.size());
    }

    // Операция с одним ключом: захватить его шард, выполнить fn(шард),
    // отпустить. Исключение из fn проходит наружу; замок отпускает
    // lock_guard.
    template <class F>
    decltype(auto) with_key(std::string_view key, F&& fn) {
        Slot& slot = *slots_[shard_of(key)];
        const std::lock_guard lock(slot.mutex);
        return std::invoke(std::forward<F>(fn), slot.shard);
    }

    // Чтение одного ключа. С std::mutex — то же, что with_key; с
    // std::shared_mutex — разделяемый захват: читатели одного шарда не ждут
    // друг друга. fn получает константный шард и изменить его не может.
    template <class F>
    decltype(auto) with_key_shared(std::string_view key, F&& fn) const {
        const Slot& slot = *slots_[shard_of(key)];
        if constexpr (requires { slot.mutex.lock_shared(); }) {
            const std::shared_lock lock(slot.mutex);
            return std::invoke(std::forward<F>(fn), std::as_const(slot.shard));
        } else {
            const std::lock_guard lock(slot.mutex);
            return std::invoke(std::forward<F>(fn), std::as_const(slot.shard));
        }
    }

    // Набор шардов, захваченных одной операцией с несколькими ключами.
    // Даёт шард по ключу — только среди захваченных.
    class Locked {
    public:
        [[nodiscard]] Shard& shard_for(std::string_view key) {
            const std::size_t index = owner_->shard_of(key);
            const auto it = std::ranges::lower_bound(indices_, index);
            if (it == indices_.end() || *it != index) {
                throw std::logic_error("shard of key '" + std::string(key) + "' is not locked");
            }
            return owner_->slots_[index]->shard;
        }

        // Захваченные шарды по возрастанию номера.
        [[nodiscard]] std::span<const std::size_t> indices() const noexcept { return indices_; }
        [[nodiscard]] Shard& shard(std::size_t index) { return owner_->slots_[index]->shard; }

    private:
        friend class BasicShardedStore;
        Locked(BasicShardedStore& owner, std::vector<std::size_t> indices)
            : owner_(&owner), indices_(std::move(indices)) {}

        BasicShardedStore* owner_;
        std::vector<std::size_t> indices_;
    };

    // Операция с несколькими ключами (MSET): захватить все их шарды, выполнить
    // fn(Locked&), отпустить.
    //
    // Порядок захвата — по возрастанию номера шарда, а не в порядке ключей.
    // При порядке ключей MSET a b в одном потоке и MSET b a в другом
    // захватывают те же два мьютекса встречно: первый держит шард a и ждёт
    // шард b, второй — наоборот, и оба ждут вечно (тест Deadlock.*). Единый
    // для всех порядок делает цикл ожидания невозможным: кто держит шард 3,
    // ждёт только шарды с номером больше 3, а держатель шарда 7 никогда не
    // ждёт шард 3.
    //
    // Номера без повторов. Два ключа в одном шарде — обычное дело, и второй
    // захват того же std::mutex в том же потоке — неопределённое поведение
    // (на практике — вечное ожидание самого себя). std::scoped_lock от этого
    // не спасает: scoped_lock(m, m) — та же ошибка. Поэтому сначала
    // sort + unique, потом захват.
    //
    // std::scoped_lock здесь не подходит и по другой причине: он принимает
    // мьютексы списком на этапе компиляции, а у MSET их столько, сколько
    // разных шардов у его ключей.
    template <class F>
    decltype(auto) with_keys(std::span<const std::string_view> keys, F&& fn) {
        std::vector<std::size_t> indices;
        indices.reserve(keys.size());
        for (const std::string_view key : keys) {
            indices.push_back(shard_of(key));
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

    // Обход всех шардов по одному: захватить, fn(номер, шард), отпустить,
    // следующий. Для KEYS, SCAN, MEMORY и сборщика TTL.
    //
    // Это не снимок: пока обход дошёл до шарда 9, шард 2 уже мог измениться.
    // Так же ведут себя KEYS и SCAN у Redis Cluster. Снимок потребовал бы
    // захватить все шарды разом и остановить на время обхода всё хранилище.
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

    // Один шард по номеру — для SCAN, у которого курсор помнит шард.
    template <class F>
    decltype(auto) with_shard(std::size_t index, F&& fn) {
        Slot& slot = *slots_.at(index);
        const std::lock_guard lock(slot.mutex);
        return std::invoke(std::forward<F>(fn), slot.shard);
    }

    // --- Сводки по всем шардам. Каждая обходит шарды по одному и снимком не
    // является (см. for_each_shard). ---------------------------------------

    [[nodiscard]] std::size_t size() const {
        std::size_t total = 0;
        for_each_shard([&](std::size_t, const Shard& shard) { total += shard.size(); });
        return total;
    }

    [[nodiscard]] std::size_t used_bytes() const {
        std::size_t total = 0;
        for_each_shard([&](std::size_t, const Shard& shard) { total += shard.used_bytes(); });
        return total;
    }

    // Предел объёма — сумма пределов шардов (make_server делит общий предел
    // поровну). Нет предела хотя бы у одного шарда — нет общего предела.
    [[nodiscard]] std::optional<std::size_t> memory_limit() const {
        std::optional<std::size_t> total = 0;
        for_each_shard([&](std::size_t, const Shard& shard) {
            const auto limit = shard.memory_limit();
            total = total && limit ? std::optional<std::size_t>(*total + *limit) : std::nullopt;
        });
        return total;
    }

    template <KeyLike K>
    [[nodiscard]] bool contains(const K& key) const {
        return with_key_shared(key_view(key), [&](const Shard& shard) { return shard.contains(key); });
    }

    [[nodiscard]] std::string_view engine_name() const noexcept { return slots_.front()->shard.engine_name(); }

    // Запись событий — во всех шардах сразу. Вызывается до того, как
    // хранилищем начали пользоваться потоки (конструктор Server).
    void record_events(bool on) {
        for_each_shard([on](std::size_t, Shard& shard) { shard.record_events(on); });
    }

private:
    struct Slot {
        explicit Slot(Shard s) : shard(std::move(s)) {}
        mutable Mutex mutex;
        Shard shard;
    };

    [[nodiscard]] static std::vector<Shard> one(Shard single) {
        std::vector<Shard> shards;
        shards.push_back(std::move(single));
        return shards;
    }

    std::vector<std::unique_ptr<Slot>> slots_;
};

using ShardedStore = BasicShardedStore<Value>;

}  // namespace kvs
