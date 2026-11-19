#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace taskq {

// Этап 11: N независимых шардов, у каждого свой мьютекс.
//
// Шард — то, что передано параметром Shard: у сервиса это хранилище очередей
// шарда, его аренды и состояния его задач (Service::Shard). Очередь живёт
// ровно в одном шарде, номер — по хешу имени очереди. Операция в одной
// очереди захватывает один шард, и потоки, работающие с очередями разных
// шардов, друг другу не мешают.
//
// Шаблон — Monitor Object (POSA2): до шарда не дотянуться иначе, как через
// with_shard, with_shards или for_each_shard, — под его мьютексом. Решает:
// забыть замок или взять не тот нельзя. Платит: всё, что делается внутри,
// делается под замком, и что туда попадёт, решает вызывающий. Отсюда два
// правила сервиса (docs/concurrency.md): под замком нет ни файла, ни сети,
// и из лямбды выходят только значения — ни ссылки, ни итератора в шард.
//
// Mutex — параметр ради звёздочки этапа: с std::shared_mutex чтения
// (with_shard_shared) идут параллельно. Сервис использует std::mutex; почему
// — в docs/benchmarks.md.
template <class Shard, class Mutex = std::mutex>
class Sharded {
public:
    explicit Sharded(std::vector<Shard> shards) {
        if (shards.empty()) {
            throw std::invalid_argument("sharded storage needs at least one shard");
        }
        slots_.reserve(shards.size());
        for (Shard& shard : shards) {
            slots_.push_back(std::make_unique<Slot>(std::move(shard)));
        }
    }

    [[nodiscard]] std::size_t shard_count() const noexcept { return slots_.size(); }

    // Номер шарда очереди. Хеш перемешивается умножением на 2^64/φ, и берутся
    // старшие биты (фибоначчиево хеширование): иначе номер шарда и номер
    // корзины в таблицах внутри шарда считались бы из одних и тех же младших
    // битов одного хеша.
    [[nodiscard]] std::size_t shard_of(std::string_view queue) const noexcept {
        const std::uint64_t mixed =
            static_cast<std::uint64_t>(std::hash<std::string_view>{}(queue)) * 0x9E3779B97F4A7C15ULL;
        return static_cast<std::size_t>((mixed >> 32) % slots_.size());
    }

    // Один шард по номеру: захватить, fn(шард), отпустить. Исключение из fn
    // проходит наружу, замок отпускает lock_guard.
    template <class F>
    decltype(auto) with_shard(std::size_t index, F&& fn) {
        Slot& slot = *slots_.at(index);
        const std::lock_guard lock(slot.mutex);
        return std::invoke(std::forward<F>(fn), slot.shard);
    }

    // Чтение. С std::mutex — то же, что with_shard; с std::shared_mutex —
    // разделяемый захват: STATUS и LIST одного шарда не ждут друг друга.
    template <class F>
    decltype(auto) with_shard_shared(std::size_t index, F&& fn) const {
        const Slot& slot = *slots_.at(index);
        if constexpr (requires { slot.mutex.lock_shared(); }) {
            const std::shared_lock lock(slot.mutex);
            return std::invoke(std::forward<F>(fn), std::as_const(slot.shard));
        } else {
            const std::lock_guard lock(slot.mutex);
            return std::invoke(std::forward<F>(fn), std::as_const(slot.shard));
        }
    }

    // Шарды, захваченные одной операцией сразу над несколькими очередями.
    class Locked {
    public:
        // Шард по номеру — только среди захваченных.
        [[nodiscard]] Shard& shard(std::size_t index) {
            if (!std::ranges::contains(indices_, index)) {
                throw std::logic_error("shard " + std::to_string(index) + " is not locked");
            }
            return owner_->slots_[index]->shard;
        }

        [[nodiscard]] std::span<const std::size_t> indices() const noexcept { return indices_; }

    private:
        friend class Sharded;
        Locked(Sharded& owner, std::vector<std::size_t> indices) : owner_(&owner), indices_(std::move(indices)) {}

        Sharded* owner_;
        std::vector<std::size_t> indices_;
    };

    // Операция над несколькими шардами (SUBMITBATCH в разные очереди, MOVE):
    // захватить все, fn(Locked&), отпустить.
    //
    // Порядок захвата — по возрастанию номера шарда, а не в порядке
    // перечисления. При порядке перечисления MOVE задачи из a в b в одном
    // потоке и из b в a в другом захватывают те же два мьютекса встречно:
    // первый держит шард a и ждёт шард b, второй — наоборот, и оба ждут
    // вечно (тест Deadlock.OpposingMovesNeverHang; наивная версия — в
    // истории коммитов). Единый для всех порядок делает цикл ожидания
    // невозможным: кто держит шард 3, ждёт только шарды с номером больше 3.
    //
    // Номера без повторов. Две очереди в одном шарде — обычное дело, и второй
    // захват того же std::mutex в том же потоке — неопределённое поведение
    // (на практике — вечное ожидание самого себя). std::scoped_lock от этого
    // не спасает: scoped_lock(m, m) — та же ошибка. Поэтому сначала sort +
    // unique, потом захват. scoped_lock здесь не годится и потому, что
    // принимает мьютексы списком на этапе компиляции, а шардов у пакета
    // столько, сколько разных шардов у его очередей.
    template <class F>
    decltype(auto) with_shards(std::vector<std::size_t> indices, F&& fn) {
        std::ranges::sort(indices);
        const auto [first, last] = std::ranges::unique(indices);
        indices.erase(first, last);
        std::vector<std::unique_lock<Mutex>> locks;
        locks.reserve(indices.size());
        for (const std::size_t index : indices) {
            locks.emplace_back(slots_.at(index)->mutex);
        }
        Locked locked(*this, std::move(indices));
        return std::invoke(std::forward<F>(fn), locked);
    }

    // Обход всех шардов по одному: захватить, fn(номер, шард), отпустить,
    // следующий. Не снимок: пока обход дошёл до шарда 9, шард 2 уже мог
    // измениться.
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

private:
    // Мьютекс не перемещается, поэтому шарды лежат по указателям.
    struct Slot {
        explicit Slot(Shard s) : shard(std::move(s)) {}
        mutable Mutex mutex;
        Shard shard;
    };

    std::vector<std::unique_ptr<Slot>> slots_;
};

}  // namespace taskq
