// Этап 12: метрики на relaxed-счётчиках, публикация конфигурации через
// release и acquire — и что бывает без них, — и очередь исходящих с потоком
// доставки.

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <latch>
#include <string>
#include <thread>
#include <vector>

#include "chat/published.hpp"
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

// Объект, по которому видно недостроенность: при построении все четыре поля
// равны номеру версии.
struct Version {
    std::uint64_t a = 0;
    std::uint64_t b = 0;
    std::uint64_t c = 0;
    std::uint64_t d = 0;
    explicit Version(std::uint64_t n) : a(n), b(n), c(n), d(n) {}
};

constexpr std::uint64_t versions = 20000;

template <std::memory_order Load, std::memory_order Store>
[[nodiscard]] std::uint64_t torn_reads() {
    chat::Published<Version, Load, Store> published(Version(0));
    std::atomic<bool> done{false};
    std::uint64_t torn = 0;
    {
        std::latch start(2);
        std::jthread reader([&] {
            start.arrive_and_wait();
            while (!done.load(std::memory_order_acquire)) {
                const Version& seen = published.get();
                if (seen.a != seen.b || seen.b != seen.c || seen.c != seen.d) {
                    ++torn;
                }
            }
        });
        std::jthread writer([&] {
            start.arrive_and_wait();
            for (std::uint64_t n = 1; n <= versions; ++n) {
                published.publish(Version(n));
            }
            done.store(true, std::memory_order_release);
        });
    }
    return torn;
}

}  // namespace

TEST(Published, AcquireReleaseReadersSeeWholeVersions) {
    EXPECT_EQ((torn_reads<std::memory_order_acquire, std::memory_order_release>()), 0U);
}

// С relaxed публикация корректна только по случайности: модель памяти C++
// разрешает читателю увидеть указатель на новый объект раньше записей его
// полей.
//
// На x86 тест почти наверняка покажет ноль. x86 — модель TSO: процессор не
// переставляет запись с записью и чтение с чтением. Переставить вправе только
// компилятор, и при relaxed он это может, просто здесь ему невыгодно. На ARM
// и POWER записи в разные строки кэша становятся видны другим ядрам в любом
// порядке — там тест показывает недостроенные объекты, а release и acquire —
// настоящие инструкции (stlr/ldar на ARMv8). На x86 они — обычные mov, и вся
// их цена — запрет перестановок компилятору.
//
// Под ThreadSanitizer тест пропускается: TSan видит в нём гонку данных, и это
// ровно то, что тест хочет показать.
TEST(Published, RelaxedMayShowHalfBuiltObjects) {
#if defined(__SANITIZE_THREAD__)
    GTEST_SKIP() << "TSan reports the relaxed publication as a data race, which is the point";
#else
    const std::uint64_t torn = torn_reads<std::memory_order_relaxed, std::memory_order_relaxed>();
    RecordProperty("torn_reads", static_cast<int>(torn));
    std::printf("relaxed publication: %llu torn reads out of %llu versions (x86 hides the reordering)\n",
                static_cast<unsigned long long>(torn), static_cast<unsigned long long>(versions));
    SUCCEED();
#endif
}

// STATS под нагрузкой в 8 потоков: у каждого своя сессия и своя комната, плюс
// общая #all с восемью участниками. Сообщение в #all доставляется семи
// остальным, в свою комнату — никому. Итог — точный.
TEST(Stats, ExactUnderEightThreads) {
    ManualClock clock;
    chat::Server server(shards_with(clock), store_with(clock));
    constexpr int threads = 8;
    constexpr int rounds = 500;
    std::vector<chat::Session> sessions;
    for (int t = 0; t < threads; ++t) {
        sessions.push_back(server.login("user" + std::to_string(t)));
        ASSERT_TRUE(server.handle(sessions.back(), "/join #all").ok);
        ASSERT_TRUE(server.handle(sessions.back(), "/join #own" + std::to_string(t)).ok);
    }
    {
        std::vector<std::jthread> workers;
        for (int t = 0; t < threads; ++t) {
            workers.emplace_back([&, t] {
                for (int i = 0; i < rounds; ++i) {
                    ASSERT_TRUE(server.handle(sessions[static_cast<std::size_t>(t)], "/msg #all hi").ok);
                    ASSERT_TRUE(
                        server.handle(sessions[static_cast<std::size_t>(t)], "/msg #own" + std::to_string(t) + " me")
                            .ok);
                }
            });
        }
    }
    server.wait_delivered();
    EXPECT_EQ(server.handle(sessions[0], "/stats").text,
              "delivered=" + std::to_string(threads * rounds * (threads - 1)) + " connections=8 rooms=9 timed-out=0");
    server.logout(sessions[0]);
    server.logout(sessions[0]);   // повторный выход — не второе отключение
    EXPECT_EQ(server.handle(sessions[1], "/stats").text,
              "delivered=" + std::to_string(threads * rounds * (threads - 1)) + " connections=7 rooms=9 timed-out=0");
}

// Получатель видит сообщения комнаты в том порядке, в каком их отправили:
// постановка в очередь исходящих — под замком шарда, очередь — FIFO,
// потребитель один.
TEST(Outbox, DeliversRoomMessagesInOrder) {
    ManualClock clock;
    chat::Server server(shards_with(clock), store_with(clock));
    chat::Session reader = server.login("reader");
    ASSERT_TRUE(server.handle(reader, "/join #room").ok);
    constexpr int writers = 4;
    constexpr int each = 250;   // 4 × 250 = 1000 — ровно ёмкость входящих (User::inbox_limit)
    std::vector<chat::Session> sessions;
    for (int w = 0; w < writers; ++w) {
        sessions.push_back(server.login("writer" + std::to_string(w)));
        ASSERT_TRUE(server.handle(sessions.back(), "/join #room").ok);
    }
    {
        std::vector<std::jthread> threads;
        for (int w = 0; w < writers; ++w) {
            threads.emplace_back([&, w] {
                for (int i = 0; i < each; ++i) {
                    ASSERT_TRUE(
                        server.handle(sessions[static_cast<std::size_t>(w)], "/msg #room " + std::to_string(i)).ok);
                }
            });
        }
    }
    server.wait_delivered();
    const std::string inbox = server.handle(reader, "/inbox").text;
    std::vector<int> last(writers, -1);
    int lines = 0;
    for (std::size_t from = 0; from < inbox.size();) {
        const std::size_t end = std::min(inbox.find('\n', from), inbox.size());
        const std::string line = inbox.substr(from, end - from);   // "#room writerN: i"
        const auto writer = static_cast<std::size_t>(line[12] - '0');
        const int index = std::stoi(line.substr(line.find(": ") + 2));
        EXPECT_GT(index, last[writer]) << line;
        last[writer] = index;
        ++lines;
        from = end + 1;
    }
    EXPECT_EQ(lines, writers * each);
    EXPECT_EQ(server.handle(reader, "/inbox").text, "(empty)");   // забрано
}

TEST(Config, GetSetAndValidation) {
    ManualClock clock;
    chat::Server server(shards_with(clock), store_with(clock));
    chat::Session alice = server.login("alice");
    EXPECT_EQ(server.handle(alice, "/config").text, "max-message=0 idle-timeout=0 max-rooms=0");
    ASSERT_TRUE(server.handle(alice, "/join #general").ok);
    EXPECT_EQ(server.handle(alice, "/config set max-message 5").text, "OK");
    EXPECT_TRUE(server.handle(alice, "/msg #general hello").ok);
    EXPECT_FALSE(server.handle(alice, "/msg #general hello!").ok);
    EXPECT_FALSE(server.handle(alice, "/config set colour red").ok);
    EXPECT_FALSE(server.handle(alice, "/config set max-rooms many").ok);
    EXPECT_EQ(server.handle(alice, "/config").text, "max-message=5 idle-timeout=0 max-rooms=0");
    // Предел комнат: создано уже одна (#general).
    EXPECT_EQ(server.handle(alice, "/config set max-rooms 2").text, "OK");
    EXPECT_TRUE(server.handle(alice, "/join #second").ok);
    EXPECT_FALSE(server.handle(alice, "/join #third").ok);
    EXPECT_TRUE(server.handle(alice, "/join #general").ok);   // существующая — не новая
}

// Предел комнат под нагрузкой: 8 потоков создают по 20 комнат при пределе
// 50 — создано ровно 50. Место под комнату занимает fetch_add: точность
// предела — от неделимости операции, а не от порядка памяти.
TEST(Config, RoomLimitIsExactUnderEightThreads) {
    ManualClock clock;
    chat::Server server(shards_with(clock), store_with(clock));
    chat::Session admin = server.login("admin");
    ASSERT_TRUE(server.handle(admin, "/config set max-rooms 50").ok);
    std::atomic<int> created{0};
    {
        std::vector<std::jthread> threads;
        for (int t = 0; t < 8; ++t) {
            threads.emplace_back([&, t] {
                chat::Session session = server.login("u" + std::to_string(t));
                for (int i = 0; i < 20; ++i) {
                    if (server.handle(session, "/join #r" + std::to_string(t) + "-" + std::to_string(i)).ok) {
                        created.fetch_add(1);
                    }
                }
            });
        }
    }
    EXPECT_EQ(created.load(), 50);
    EXPECT_EQ(server.handle(admin, "/stats").text.find("rooms=50") != std::string::npos, true);
}

// Таймаут неактивности из конфигурации: сборщик читает его каждым проходом.
TEST(Config, IdleTimeoutAppliesToTheRunningSweeper) {
    ManualClock clock;
    chat::Server server(shards_with(clock), store_with(clock));
    chat::Session alice = server.login("alice");
    chat::Session bob = server.login("bob");
    server.start_sweeper(1ms, 1h);
    clock.advance(10min);
    std::this_thread::sleep_for(20ms);
    EXPECT_EQ(server.timed_out(), 0U);   // час ещё не прошёл
    ASSERT_TRUE(server.handle(alice, "/config set idle-timeout 60").ok);   // alice тем самым активна
    const auto deadline = std::chrono::steady_clock::now() + 10s;
    while (server.timed_out() == 0 && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(1ms);
    }
    EXPECT_EQ(server.timed_out(), 1U);   // bob — десять минут без дела
    EXPECT_EQ(server.handle(alice, "/stats").text.find("timed-out=1") != std::string::npos, true);
}

// Два писателя меняют разные поля одновременно: ни одно изменение не
// потеряно.
TEST(Config, ConcurrentSetsOfDifferentFieldsBothLand) {
    ManualClock clock;
    chat::Server server(shards_with(clock), store_with(clock));
    chat::Session one_session = server.login("one");
    chat::Session two_session = server.login("two");
    for (int round = 1; round <= 300; ++round) {
        std::latch start(2);
        {
            std::jthread one([&] {
                start.arrive_and_wait();
                static_cast<void>(server.handle(one_session, "/config set max-message " + std::to_string(round)));
            });
            std::jthread two([&] {
                start.arrive_and_wait();
                static_cast<void>(server.handle(two_session, "/config set max-rooms " + std::to_string(round)));
            });
        }
        ASSERT_EQ(server.handle(one_session, "/config").text,
                  "max-message=" + std::to_string(round) + " idle-timeout=0 max-rooms=" + std::to_string(round));
    }
}
