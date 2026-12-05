#pragma once

#include <atomic>
#include <chrono>

#include "taskq/clock.hpp"

namespace taskq::testing {

// Подставные часы: время стоит, пока тест не сдвинет его сам. advance двигает
// и монотонные, и системные часы. Ни одной реальной паузы — тест «аренда
// истекла через десять минут» выполняется мгновенно.
class ManualClock final : public IClock {
public:
    [[nodiscard]] Instant now() const noexcept override { return steady_.load(); }
    [[nodiscard]] std::chrono::system_clock::time_point wall() const noexcept override { return wall_.load(); }

    void advance(std::chrono::seconds by) noexcept {
        steady_.store(steady_.load() + by);
        wall_.store(wall_.load() + by);
    }
    void set_wall(std::chrono::system_clock::time_point at) noexcept { wall_.store(at); }

private:
    // Этап 11: часы читают фоновый сборщик и потоки команд, пока тест их
    // двигает, — atomic, иначе это гонка данных. Двигает только один поток,
    // поэтому load и store по отдельности достаточно.
    std::atomic<Instant> steady_{};
    std::atomic<std::chrono::system_clock::time_point> wall_{};
};

}  // namespace taskq::testing
