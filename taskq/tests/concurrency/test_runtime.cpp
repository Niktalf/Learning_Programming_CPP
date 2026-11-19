// Этап 12: метрики на relaxed-счётчиках, генератор номеров, публикация
// конфигурации через release и acquire — и что бывает без них, — и очередь
// уведомлений с потоком издателя.

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <latch>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "support.hpp"
#include "taskq/published.hpp"

using taskq::testing::ManualClock;
using taskq::testing::run;

namespace {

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
    taskq::Published<Version, Load, Store> published(Version(0));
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

// Издатель, запоминающий события, — из потока издателя, под своим мьютексом.
class Recording final : public taskq::IEventPublisher {
public:
    explicit Recording(std::shared_ptr<std::vector<taskq::DomainEvent>> into) : into_(std::move(into)) {}
    void publish(const taskq::DomainEvent& event) override { into_->push_back(event); }

private:
    std::shared_ptr<std::vector<taskq::DomainEvent>> into_;
};

[[nodiscard]] taskq::TaskId id_of(const taskq::DomainEvent& event) {
    return taskq::task_of(event);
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
// переставляет запись с записью и чтение с чтением, так что поля уходят в
// память раньше указателя, а читаются после него. Переставить вправе только
// компилятор, и при relaxed он это может, просто здесь ему невыгодно. На ARM
// и POWER записи в разные строки кэша становятся видны другим ядрам в любом
// порядке — там тест показывает недостроенные объекты, а release и acquire
// превращаются в настоящие инструкции (stlr/ldar на ARMv8). На x86 они — обычные
// mov, и вся их цена — запрет перестановок компилятору.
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

// Номера уникальны: 8 потоков, 100 000 постановок в 16 очередей 16 шардов.
// Номера выдаёт fetch_add с relaxed — уникальность от порядка памяти не
// зависит (Service::reserve_ids).
TEST(Ids, UniqueUnderEightThreads) {
    ManualClock clock;
    const auto service = taskq::testing::sharded_service(clock);
    for (int q = 0; q < 16; ++q) {
        ASSERT_TRUE(run(*service, "CREATE q" + std::to_string(q)).ok);
    }
    constexpr int threads = 8;
    constexpr int per_thread = 12500;
    std::vector<std::vector<taskq::TaskId>> ids(threads);
    {
        std::vector<std::jthread> workers;
        for (int t = 0; t < threads; ++t) {
            workers.emplace_back([&, t] {
                for (int i = 0; i < per_thread; ++i) {
                    const std::string reply = run(*service, "SUBMIT q" + std::to_string((t + i) % 16) + " job").text;
                    ids[static_cast<std::size_t>(t)].push_back(std::stoull(reply.substr(6)));   // "OK id=N"
                }
            });
        }
    }
    std::set<taskq::TaskId> all;
    for (const auto& part : ids) {
        all.insert(part.begin(), part.end());
    }
    EXPECT_EQ(all.size(), static_cast<std::size_t>(threads * per_thread));
    EXPECT_EQ(*all.begin(), 1U);
    EXPECT_EQ(*all.rbegin(), static_cast<taskq::TaskId>(threads * per_thread));
}

// STATS под нагрузкой: 8 потоков, известное число постановок, подтверждений
// и провалов. Итог точный: relaxed не теряет инкрементов.
TEST(Stats, ExactUnderEightThreads) {
    ManualClock clock;
    const auto service = taskq::testing::sharded_service(clock);
    constexpr int threads = 8;
    constexpr int rounds = 1000;
    for (int t = 0; t < threads; ++t) {
        ASSERT_TRUE(run(*service, "CREATE own" + std::to_string(t)).ok);
        ASSERT_TRUE(run(*service, "WORKER w" + std::to_string(t)).ok);
    }
    {
        std::vector<std::jthread> workers;
        for (int t = 0; t < threads; ++t) {
            workers.emplace_back([&, t] {
                const std::string queue = "own" + std::to_string(t);
                const std::string worker = " w" + std::to_string(t);
                for (int i = 0; i < rounds; ++i) {
                    ASSERT_TRUE(run(*service, "SUBMIT " + queue + " job").ok);
                    const std::string leased = run(*service, "POLL " + queue + worker).text;
                    const std::string id = leased.substr(3, leased.find(' ') - 3);
                    // Каждая третья — провал (попытка одна), остальные — ACK.
                    ASSERT_TRUE(run(*service, (i % 3 == 0 ? "FAIL " : "ACK ") + id + worker).ok);
                }
            });
        }
    }
    EXPECT_EQ(run(*service, "STATS").text, "submitted=8000 completed=5328 failed=2672 expired=0 workers=8");
    ASSERT_TRUE(run(*service, "GONE w0").ok);
    EXPECT_EQ(run(*service, "STATS").text, "submitted=8000 completed=5328 failed=2672 expired=0 workers=7");
}

TEST(Stats, CountsLeasesReturnedByTheReaper) {
    ManualClock clock;
    const auto service = taskq::testing::sharded_service(clock);
    service->set_lease_timeout(std::chrono::seconds(10));
    for (const char* line : {"CREATE build", "SUBMIT build a", "SUBMIT build b", "POLL build", "POLL build"}) {
        ASSERT_TRUE(run(*service, line).ok) << line;
    }
    clock.advance(std::chrono::seconds(11));
    ASSERT_EQ(service->reap_now()->returned, 2U);
    EXPECT_EQ(run(*service, "STATS").text, "submitted=2 completed=0 failed=0 expired=2 workers=0");
}

TEST(Config, GetSetAndValidation) {
    ManualClock clock;
    const auto service = taskq::testing::sharded_service(clock);
    EXPECT_EQ(run(*service, "CONFIG GET").text, "lease-timeout=300 max-body=0 attempts=1");
    ASSERT_TRUE(run(*service, "CREATE build").ok);
    EXPECT_EQ(run(*service, "CONFIG SET max-body 4").text, "OK");
    EXPECT_TRUE(run(*service, "SUBMIT build abcd").ok);
    EXPECT_FALSE(run(*service, "SUBMIT build abcde").ok);
    EXPECT_FALSE(run(*service, "CONFIG SET colour red").ok);
    EXPECT_FALSE(run(*service, "CONFIG SET attempts 0").ok);
    EXPECT_FALSE(run(*service, "CONFIG SET lease-timeout soon").ok);
    // Отказ не публикует новой версии: прежняя на месте.
    EXPECT_EQ(run(*service, "CONFIG GET").text, "lease-timeout=300 max-body=4 attempts=1");

    // Срок аренды: новая версия действует со следующего POLL.
    EXPECT_EQ(run(*service, "CONFIG SET lease-timeout 5").text, "OK");
    ASSERT_TRUE(run(*service, "POLL build").ok);
    clock.advance(std::chrono::seconds(6));
    EXPECT_EQ(service->reap_now()->returned, 1U);

    // Повторы: две попытки — первый FAIL возвращает задачу в очередь.
    EXPECT_EQ(run(*service, "CONFIG SET attempts 2").text, "OK");
    ASSERT_TRUE(run(*service, "POLL build").ok);
    EXPECT_EQ(run(*service, "FAIL 1").text, "OK, retry 2 of 2 in 0s");
}

// Два писателя меняют разные поля одновременно: ни одно изменение не
// потеряно — чтение-изменение-публикация идёт под мьютексом писателей.
TEST(Config, ConcurrentSetsOfDifferentFieldsBothLand) {
    ManualClock clock;
    const auto service = taskq::testing::sharded_service(clock);
    for (int round = 1; round <= 300; ++round) {
        std::latch start(2);
        {
            std::jthread one([&] {
                start.arrive_and_wait();
                static_cast<void>(run(*service, "CONFIG SET max-body " + std::to_string(round)));
            });
            std::jthread two([&] {
                start.arrive_and_wait();
                static_cast<void>(run(*service, "CONFIG SET lease-timeout " + std::to_string(round)));
            });
        }
        ASSERT_EQ(run(*service, "CONFIG GET").text, "lease-timeout=" + std::to_string(round) +
                                                        " max-body=" + std::to_string(round) + " attempts=1");
    }
}

// Очередь уведомлений: события из восьми потоков доходят до издателя все, а
// события одной задачи — в том порядке, в каком случились: submitted, leased,
// completed.
TEST(Notifier, DeliversEveryEventInPerTaskOrder) {
    ManualClock clock;
    const auto events = std::make_shared<std::vector<taskq::DomainEvent>>();
    const auto service = taskq::testing::sharded_service(clock, 16, std::make_unique<Recording>(events));
    service->start_notifier();
    constexpr int threads = 8;
    constexpr int rounds = 1000;
    for (int t = 0; t < threads; ++t) {
        ASSERT_TRUE(run(*service, "CREATE own" + std::to_string(t)).ok);
    }
    {
        std::vector<std::jthread> workers;
        for (int t = 0; t < threads; ++t) {
            workers.emplace_back([&, t] {
                const std::string queue = "own" + std::to_string(t);
                for (int i = 0; i < rounds; ++i) {
                    ASSERT_TRUE(run(*service, "SUBMIT " + queue + " job").ok);
                    const std::string leased = run(*service, "POLL " + queue).text;
                    ASSERT_TRUE(run(*service, "ACK " + leased.substr(3, leased.find(' ') - 3)).ok);
                }
            });
        }
    }
    service->wait_published();
    ASSERT_EQ(events->size(), static_cast<std::size_t>(3 * threads * rounds));
    EXPECT_EQ(service->lost_events(), 0U);
    std::map<taskq::TaskId, std::size_t> step;   // сколько событий задачи уже пришло
    for (const taskq::DomainEvent& event : *events) {
        const std::size_t expected = event.index();
        const std::size_t seen = step[id_of(event)]++;
        // Порядок альтернатив в DomainEvent: TaskSubmitted, TaskLeased,
        // TaskCompleted — первые три (events.hpp).
        ASSERT_EQ(expected, seen) << "task " << id_of(event);
    }
}
