// Этап 11: фоновый сборщик на std::jthread — работает без реальных пауз
// по часам хранилища, останавливается сразу, повторный запуск отбрасывает
// (Balking, домашнее задание).

#include <gtest/gtest.h>

#include <chrono>
#include <future>
#include <latch>
#include <memory>
#include <optional>
#include <semaphore>
#include <string>
#include <thread>
#include <vector>

#include "kvs/events.hpp"
#include "kvs/server.hpp"
#include "manual_clock.hpp"

using namespace std::chrono_literals;
using kvs::testing::ManualClock;

namespace {

[[nodiscard]] kvs::Store store_with(const ManualClock& clock) {
    return kvs::Store(kvs::make_engine<kvs::StoreEntry<kvs::Value>>(kvs::default_engine_kind()), std::nullopt,
                      clock);
}

// Ждать условия не дольше limit, проверяя его часто. Реальное время здесь —
// только верхняя граница на случай ошибки: сработавший тест не ждёт.
template <class Condition>
[[nodiscard]] bool eventually(Condition condition, std::chrono::milliseconds limit = 10s) {
    const auto deadline = std::chrono::steady_clock::now() + limit;
    while (std::chrono::steady_clock::now() < deadline) {
        if (condition()) {
            return true;
        }
        std::this_thread::sleep_for(1ms);
    }
    return condition();
}

// Издатель, который на первом событии останавливается и ждёт разрешения.
// Сборщик публикует KeyExpired под замком шарда, так что, пока издатель
// стоит, проход сборщика гарантированно идёт — и можно проверить, что
// второй запрос сборки не ждёт и не запускает второй проход.
class GatePublisher final : public kvs::IEventPublisher {
public:
    struct Gate {
        std::binary_semaphore entered{0};
        std::binary_semaphore open{0};
    };
    explicit GatePublisher(std::shared_ptr<Gate> gate) : gate_(std::move(gate)) {}
    void publish(const kvs::DomainEvent& event) override {
        if (std::holds_alternative<kvs::KeyExpired>(event) && !passed_) {
            passed_ = true;
            gate_->entered.release();
            gate_->open.acquire();
        }
    }

private:
    std::shared_ptr<Gate> gate_;
    bool passed_ = false;
};

}  // namespace

TEST(Sweeper, RemovesExpiredKeysInBackground) {
    ManualClock clock;
    kvs::Server server(store_with(clock));
    ASSERT_TRUE(server.handle("SET a 1").ok);
    ASSERT_TRUE(server.handle("EXPIRE a 60").ok);
    server.start_sweeper(1ms);
    // Час по часам хранилища — мгновенно по настоящим.
    clock.advance(1h);
    EXPECT_TRUE(eventually([&] { return !server.store().contains("a"); }));
}

TEST(Sweeper, StopsAtOnceNotAfterItsPeriod) {
    // Период — час. Ожидание на condition_variable_any со stop_token
    // прерывается запросом остановки сразу; со sleep_for и флагом
    // деструктор ждал бы час.
    const auto started = std::chrono::steady_clock::now();
    {
        kvs::Server server;
        server.start_sweeper(std::chrono::hours(1));
        std::this_thread::sleep_for(10ms);   // сборщик уже спит
    }
    EXPECT_LT(std::chrono::steady_clock::now() - started, 2s);
}

TEST(Sweeper, SecondRequestBalksWhileSweepRuns) {
    ManualClock clock;
    auto gate = std::make_shared<GatePublisher::Gate>();
    kvs::Server server(store_with(clock), nullptr, nullptr, std::make_unique<GatePublisher>(gate));
    ASSERT_TRUE(server.handle("SET a 1").ok);
    ASSERT_TRUE(server.handle("EXPIRE a 1").ok);
    clock.advance(1s);

    std::future<std::optional<std::size_t>> first = std::async(std::launch::async, [&] { return server.sweep(); });
    gate->entered.acquire();   // первый проход стоит внутри издателя

    // Второй запрос — тот же проход по шардам: не ждёт и не идёт второй раз.
    const auto asked = std::chrono::steady_clock::now();
    EXPECT_EQ(server.sweep(), std::nullopt);
    EXPECT_LT(std::chrono::steady_clock::now() - asked, 1s);
    // COMPACT в это время тоже уступает.
    std::future<std::optional<std::size_t>> compaction = server.compact();
    ASSERT_TRUE(compaction.valid());
    EXPECT_EQ(compaction.get(), std::nullopt);
    EXPECT_EQ(server.handle("COMPACTION").text, "last compaction skipped: collector was running");

    gate->open.release();
    EXPECT_EQ(first.get(), 1u);
    EXPECT_EQ(server.sweep(), 0u);   // проход закончился — следующий идёт как обычно
}

TEST(Sweeper, CompactWhileCompactingIsRefused) {
    ManualClock clock;
    auto gate = std::make_shared<GatePublisher::Gate>();
    kvs::Server server(store_with(clock), nullptr, nullptr, std::make_unique<GatePublisher>(gate));
    ASSERT_TRUE(server.handle("SET a 1").ok);
    ASSERT_TRUE(server.handle("EXPIRE a 1").ok);
    clock.advance(1s);
    EXPECT_EQ(server.handle("COMPACT").text, "compaction started");
    gate->entered.acquire();
    EXPECT_EQ(server.handle("COMPACT").text, "compaction already running");
    EXPECT_EQ(server.handle("COMPACTION").text, "compaction running");
    gate->open.release();
    EXPECT_TRUE(eventually([&] { return server.handle("COMPACTION").text == "last compaction removed 1 keys"; }));
}
