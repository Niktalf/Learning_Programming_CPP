#pragma once

// Этап 11: общее для многопоточных тестов — сервис из шестнадцати шардов,
// очереди в заданных шардах, ожидание условия и шлюз, останавливающий поток
// в нужной точке.

#include <chrono>
#include <cstddef>
#include <memory>
#include <semaphore>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "manual_clock.hpp"
#include "taskq/engine_kind.hpp"
#include "taskq/events.hpp"
#include "taskq/handler.hpp"
#include "taskq/journal.hpp"
#include "taskq/service.hpp"

namespace taskq::testing {

[[nodiscard]] inline std::unique_ptr<Service> sharded_service(const IClock& clock, std::size_t shards = 16,
                                                              std::unique_ptr<IEventPublisher> events = nullptr,
                                                              std::unique_ptr<ILogSink> log = nullptr) {
    std::vector<TaskStore> stores;
    stores.reserve(shards);
    for (std::size_t i = 0; i < shards; ++i) {
        stores.emplace_back(make_task_index<TaskStore::IndexEntry>(default_engine_kind()), clock);
    }
    return std::make_unique<Service>(std::move(stores), clock, std::move(log), RetryPolicy(), std::move(events));
}

// Имя очереди, которая попадает в тот же шард, что other (same = true), или
// в другой (same = false).
[[nodiscard]] inline std::string queue_near(const Service& service, const std::string& other, bool same,
                                            const std::string& prefix = "q") {
    for (int i = 0;; ++i) {
        std::string candidate = prefix + std::to_string(i);
        if (candidate != other && (service.shard_of(candidate) == service.shard_of(other)) == same) {
            return candidate;
        }
    }
}

inline Response run(Service& service, const std::string& line) { return handle(service, line); }

template <class Condition>
[[nodiscard]] bool eventually(Condition condition,
                              std::chrono::milliseconds limit = std::chrono::milliseconds(10000)) {
    const auto deadline = std::chrono::steady_clock::now() + limit;
    while (std::chrono::steady_clock::now() < deadline) {
        if (condition()) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return condition();
}

// Шлюз: поток, дошедший до pass, ждёт, пока тест не откроет.
struct Gate {
    std::binary_semaphore entered{0};
    std::binary_semaphore open{0};
    void pass() {
        entered.release();
        open.acquire();
    }
};

// Издатель, который на первом событии вида E останавливается в шлюзе.
// Сервис публикует под замком шарда, так что, пока издатель стоит, операция,
// породившая событие, гарантированно идёт.
template <class E>
class GatePublisher final : public IEventPublisher {
public:
    explicit GatePublisher(std::shared_ptr<Gate> gate) : gate_(std::move(gate)) {}
    void publish(const DomainEvent& event) override {
        if (std::holds_alternative<E>(event) && !passed_) {
            passed_ = true;
            gate_->pass();
        }
    }

private:
    std::shared_ptr<Gate> gate_;
    bool passed_ = false;
};

}  // namespace taskq::testing
