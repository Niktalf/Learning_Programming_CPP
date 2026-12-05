#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <unordered_map>
#include <vector>

#include "taskq/task.hpp"

namespace taskq {

// Этап 11: в каком шарде задача.
//
// Шард выбирается по имени очереди, а ACK, FAIL, RELEASE, STATUS, BUMP,
// DELAY и MOVE приходят с номером задачи. Значит, нужен общий для всех
// шардов индекс «номер → шард». Под одним мьютексом он стал бы
// последовательной частью каждой такой команды — по Амдалу ускорение
// упёрлось бы в него при любом числе шардов. Поэтому и он разбит на полосы
// (lock striping) по номеру задачи: полоса — номер по модулю числа полос,
// у каждой свой мьютекс и своя таблица. Соседние номера — в разных полосах,
// а соседние номера и ставятся подряд. Замер с одной полосой против 64 —
// docs/benchmarks.md, часть 2.
//
// Запись о задаче остаётся и после её завершения: STATUS завершённой
// задачи должен ответить done, а не «нет такой задачи».
class TaskDirectory {
public:
    explicit TaskDirectory(std::size_t stripes = default_stripes) {
        if (stripes == 0) {
            throw std::invalid_argument("task directory needs at least one stripe");
        }
        stripes_.reserve(stripes);
        for (std::size_t i = 0; i < stripes; ++i) {
            stripes_.push_back(std::make_unique<Stripe>());
        }
    }

    static constexpr std::size_t default_stripes = 64;

    [[nodiscard]] std::size_t stripe_count() const noexcept { return stripes_.size(); }

    [[nodiscard]] std::optional<std::size_t> find(TaskId id) const {
        const Stripe& stripe = stripe_of(id);
        const std::lock_guard lock(stripe.mutex);
        const auto it = stripe.shards.find(id);
        if (it == stripe.shards.end()) {
            return std::nullopt;
        }
        return it->second;
    }

    // Новая задача. Может бросить (узел таблицы); вызывается в подготовке
    // команды, до изменений шарда.
    void insert(TaskId id, std::size_t shard) {
        Stripe& stripe = stripe_of(id);
        const std::lock_guard lock(stripe.mutex);
        stripe.shards.insert_or_assign(id, static_cast<std::uint32_t>(shard));
    }

    // Откат неудачной постановки. Не бросает.
    void erase(TaskId id) noexcept {
        Stripe& stripe = stripe_of(id);
        const std::lock_guard lock(stripe.mutex);
        stripe.shards.erase(id);
    }

    // MOVE в очередь другого шарда: запись уже есть, меняется только номер
    // шарда — без выделения памяти, не бросает.
    void relocate(TaskId id, std::size_t shard) noexcept {
        Stripe& stripe = stripe_of(id);
        const std::lock_guard lock(stripe.mutex);
        if (const auto it = stripe.shards.find(id); it != stripe.shards.end()) {
            it->second = static_cast<std::uint32_t>(shard);
        }
    }

private:
    struct Stripe {
        mutable std::mutex mutex;
        std::unordered_map<TaskId, std::uint32_t> shards;
    };

    [[nodiscard]] Stripe& stripe_of(TaskId id) noexcept { return *stripes_[id % stripes_.size()]; }
    [[nodiscard]] const Stripe& stripe_of(TaskId id) const noexcept { return *stripes_[id % stripes_.size()]; }

    std::vector<std::unique_ptr<Stripe>> stripes_;
};

}  // namespace taskq
