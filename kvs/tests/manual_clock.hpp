#pragma once

#include <atomic>
#include <chrono>

#include "kvs/clock.hpp"

namespace kvs::testing {

// Подставные часы: время стоит, пока тест не сдвинет его сам. Ни одной
// реальной паузы — тест на «прошло десять минут» выполняется мгновенно.
class ManualClock final : public IClock {
public:
    [[nodiscard]] std::chrono::steady_clock::time_point now() const noexcept override { return now_.load(); }
    void advance(std::chrono::steady_clock::duration by) noexcept { now_.store(now_.load() + by); }

private:
    // Этап 11: часы читает и фоновый сборщик, пока тест их двигает, —
    // atomic, иначе это гонка данных. Двигает только поток теста, поэтому
    // load и store по отдельности достаточно.
    std::atomic<std::chrono::steady_clock::time_point> now_{};
};

}  // namespace kvs::testing
