#pragma once

#include <atomic>
#include <chrono>

#include "chat/clock.hpp"

namespace chat::testing {

// Подставные часы: время стоит, пока тест не сдвинет его сам. advance двигает
// и монотонные, и системные часы; set_wall ставит системные на нужный
// момент — тестам истории по времени нужны известные отметки.
class ManualClock final : public IClock {
public:
    [[nodiscard]] std::chrono::steady_clock::time_point now() const noexcept override { return steady_.load(); }
    [[nodiscard]] std::chrono::system_clock::time_point wall() const noexcept override { return wall_.load(); }

    void advance(std::chrono::steady_clock::duration by) noexcept {
        steady_.store(steady_.load() + by);
        wall_.store(wall_.load() + std::chrono::duration_cast<std::chrono::system_clock::duration>(by));
    }
    void set_wall_ms(long long ms) noexcept {
        wall_.store(std::chrono::system_clock::time_point(std::chrono::milliseconds(ms)));
    }

private:
    // Этап 11: часы читает и фоновый сборщик, пока тест их двигает, —
    // atomic, иначе это гонка данных. Двигает только поток теста, поэтому
    // load и store по отдельности достаточно.
    std::atomic<std::chrono::steady_clock::time_point> steady_{};
    std::atomic<std::chrono::system_clock::time_point> wall_{};
};

}  // namespace chat::testing
