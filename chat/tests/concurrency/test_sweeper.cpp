// Этап 11: фоновый сборщик неактивных сессий на std::jthread — работает без
// реальных пауз по часам хранилища, останавливается сразу, повторный запуск
// отбрасывает (Balking, домашнее задание). И асинхронная выгрузка /archive.

#include <gtest/gtest.h>

#include <chrono>
#include <future>
#include <memory>
#include <optional>
#include <semaphore>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <variant>
#include <vector>

#include "chat/archive.hpp"
#include "chat/events.hpp"
#include "chat/server.hpp"
#include "manual_clock.hpp"

using namespace std::chrono_literals;
using chat::testing::ManualClock;

namespace {

[[nodiscard]] chat::ChatStore store_with(const ManualClock& clock) {
    return chat::ChatStore(chat::make_chat_store<chat::ChatStore::Room>(chat::default_engine_kind()),
                           chat::ChatStore::default_history_capacity, clock);
}

[[nodiscard]] std::vector<chat::ChatStore> shards_with(const ManualClock& clock) {
    std::vector<chat::ChatStore> shards;
    for (int i = 0; i < 16; ++i) {
        shards.push_back(store_with(clock));
    }
    return shards;
}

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

// Шлюз: блокирует поток в заданной точке, пока тест не откроет.
struct Gate {
    std::binary_semaphore entered{0};
    std::binary_semaphore open{0};
    void pass() {
        entered.release();
        open.acquire();
    }
};

// Издатель, который на первом UserLeft останавливается. Сборщик отдаёт
// события под замком шарда, так что, пока издатель стоит, проход сборщика
// гарантированно идёт.
class GatePublisher final : public chat::IEventPublisher {
public:
    explicit GatePublisher(std::shared_ptr<Gate> gate) : gate_(std::move(gate)) {}
    void publish(const chat::DomainEvent& event) override {
        if (std::holds_alternative<chat::UserLeft>(event) && !passed_) {
            passed_ = true;
            gate_->pass();
        }
    }

private:
    std::shared_ptr<Gate> gate_;
    bool passed_ = false;
};

// Архив в памяти; с шлюзом — останавливается посреди записи.
class MemoryArchive final : public chat::IArchiveSink {
public:
    explicit MemoryArchive(std::shared_ptr<Gate> gate = nullptr) : gate_(std::move(gate)) {}
    std::string write(std::string_view room, std::span<const std::string> lines) override {
        if (gate_) {
            gate_->pass();
        }
        if (room == "#broken") {
            throw std::runtime_error("disk full");
        }
        written = std::vector<std::string>(lines.begin(), lines.end());
        return "memory:" + std::string(room);
    }
    std::vector<std::string> written;

private:
    std::shared_ptr<Gate> gate_;
};

}  // namespace

TEST(Sweeper, DisconnectsIdleUsersInstantly) {
    ManualClock clock;
    chat::Server server(shards_with(clock), store_with(clock));
    chat::Session alice = server.login("alice");
    chat::Session bob = server.login("bob");
    ASSERT_TRUE(server.handle(alice, "/join #general").ok);
    ASSERT_TRUE(server.handle(bob, "/join #general").ok);
    clock.advance(10min);
    ASSERT_TRUE(server.handle(alice, "/msg #general still here").ok);   // alice активна
    clock.advance(1min);
    // Десять минут по часам хранилища — мгновенно по настоящим.
    EXPECT_EQ(server.sweep(5min), 1u);
    EXPECT_EQ(server.handle(alice, "/who #general").text, "alice");
    EXPECT_FALSE(server.handle(bob, "/msg #general hello?").ok);   // сессии bob больше нет
    EXPECT_EQ(server.timed_out(), 1u);
    // Ник освобождён: можно войти заново.
    EXPECT_NO_THROW(static_cast<void>(server.login("bob")));
}

TEST(Sweeper, RunsInBackground) {
    ManualClock clock;
    chat::Server server(shards_with(clock), store_with(clock));
    chat::Session alice = server.login("alice");
    ASSERT_TRUE(server.handle(alice, "/join #general").ok);
    server.start_sweeper(1ms, 5min);
    clock.advance(1h);
    EXPECT_TRUE(eventually([&] { return !server.chat().find_user("alice"); }));
}

TEST(Sweeper, StopsAtOnceNotAfterItsPeriod) {
    // Период — час. Ожидание на condition_variable_any со stop_token
    // прерывается запросом остановки сразу; со sleep_for и флагом
    // деструктор ждал бы час.
    const auto started = std::chrono::steady_clock::now();
    {
        chat::Server server;
        server.start_sweeper(std::chrono::hours(1), 5min);
        std::this_thread::sleep_for(10ms);
    }
    EXPECT_LT(std::chrono::steady_clock::now() - started, 2s);
}

TEST(Sweeper, SecondRequestBalksWhileSweepRuns) {
    ManualClock clock;
    auto gate = std::make_shared<Gate>();
    chat::Server server(shards_with(clock), store_with(clock), nullptr, std::make_unique<GatePublisher>(gate));
    chat::Session alice = server.login("alice");
    ASSERT_TRUE(server.handle(alice, "/join #general").ok);
    clock.advance(1h);

    std::future<std::optional<std::size_t>> first = std::async(std::launch::async, [&] { return server.sweep(5min); });
    gate->entered.acquire();   // первый проход стоит внутри издателя

    const auto asked = std::chrono::steady_clock::now();
    EXPECT_EQ(server.sweep(5min), std::nullopt);   // не ждёт и не идёт второй раз
    EXPECT_LT(std::chrono::steady_clock::now() - asked, 1s);

    gate->open.release();
    EXPECT_EQ(first.get(), 1u);
    EXPECT_EQ(server.sweep(5min), 0u);   // следующий проход — как обычно
}

TEST(Archive, ResultComesThroughFuture) {
    auto archive = std::make_unique<MemoryArchive>();
    MemoryArchive* const written = archive.get();
    chat::Server server(chat::ChatStore(), nullptr, nullptr, std::move(archive));
    chat::Session alice = server.login("alice");
    ASSERT_TRUE(server.handle(alice, "/join #general").ok);
    ASSERT_TRUE(server.handle(alice, "/msg #general hello").ok);
    std::future<std::string> result = server.archive("#general");
    ASSERT_TRUE(result.valid());
    EXPECT_EQ(result.get(), "memory:#general");
    ASSERT_EQ(written->written.size(), 2u);
    EXPECT_NE(written->written.back().find("hello"), std::string::npos);
    EXPECT_TRUE(eventually([&] { return server.handle(alice, "/archived #general").text == "archived to memory:#general"; }));
}

TEST(Archive, SecondArchiveOfTheRoomWaitsForNothing) {
    auto gate = std::make_shared<Gate>();
    chat::Server server(chat::ChatStore(), nullptr, nullptr, std::make_unique<MemoryArchive>(gate));
    chat::Session alice = server.login("alice");
    ASSERT_TRUE(server.handle(alice, "/join #general").ok);
    EXPECT_EQ(server.handle(alice, "/archive #general").text, "archive started");
    gate->entered.acquire();   // первая выгрузка стоит посреди записи
    EXPECT_EQ(server.handle(alice, "/archive #general").text, "archive already running");
    EXPECT_EQ(server.handle(alice, "/archived #general").text, "archive running");
    // Комнаты чата при этом свободны: копия снята, замок отпущен.
    EXPECT_TRUE(server.handle(alice, "/msg #general during archive").ok);
    gate->open.release();
    EXPECT_TRUE(eventually([&] { return server.handle(alice, "/archived #general").text.starts_with("archived to"); }));
}

TEST(Archive, FailureReachesTheFuture) {
    chat::Server server(chat::ChatStore(), nullptr, nullptr, std::make_unique<MemoryArchive>());
    chat::Session alice = server.login("alice");
    ASSERT_TRUE(server.handle(alice, "/join #broken").ok);
    std::future<std::string> result = server.archive("#broken");
    EXPECT_THROW(static_cast<void>(result.get()), std::runtime_error);
    EXPECT_TRUE(eventually([&] { return server.handle(alice, "/archived #broken").text == "archive failed: disk full"; }));
}

TEST(Archive, UnknownRoomAndNoArchive) {
    chat::Server without;
    EXPECT_ANY_THROW(static_cast<void>(without.archive("#general")));
    chat::Server server(chat::ChatStore(), nullptr, nullptr, std::make_unique<MemoryArchive>());
    EXPECT_ANY_THROW(static_cast<void>(server.archive("#nowhere")));
}
