#pragma once

// Этап 11: PURGE отвечает сразу, а очищает очередь в своём потоке; итог —
// PURGED. Тестам прошлых этапов нужен итог: запустить и дождаться.

#include <chrono>
#include <string>
#include <thread>

#include "taskq/handler.hpp"
#include "taskq/service.hpp"

namespace taskq::testing {

// Ответ PURGED после того, как очистка закончилась.
[[nodiscard]] inline std::string purge_and_wait(Service& service, const std::string& queue) {
    const Response started = handle(service, "PURGE " + queue);
    if (!started.ok) {
        return started.text;
    }
    for (;;) {
        Response result = handle(service, "PURGED " + queue);
        if (result.text != "purging") {
            return result.text;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}

}  // namespace taskq::testing
