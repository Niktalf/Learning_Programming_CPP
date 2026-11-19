// Этап 11: фоновый сборщик аренд на std::jthread — работает без реальных
// пауз по часам IClock, опрашивает индекс по сроку, останавливается сразу,
// повторный запуск отбрасывает (Balking, домашнее задание). И PURGE в фоне
// с результатом через std::future.

#include <gtest/gtest.h>

#include <chrono>
#include <future>
#include <memory>
#include <string>
#include <thread>

#include "support.hpp"

using namespace std::chrono_literals;
using taskq::testing::Gate;
using taskq::testing::GatePublisher;
using taskq::testing::ManualClock;
using taskq::testing::eventually;
using taskq::testing::run;

TEST(Reaper, ReturnsExpiredLeasesInstantly) {
    ManualClock clock;
    const auto service = taskq::testing::sharded_service(clock);
    service->set_lease_timeout(300s);
    for (const char* line : {"CREATE build", "SUBMIT build a", "SUBMIT build b", "POLL build", "POLL build"}) {
        ASSERT_TRUE(run(*service, line).ok) << line;
    }
    clock.advance(299s);
    EXPECT_EQ(service->reap_now()->returned, 0u);
    // Пять минут аренды — мгновенно по настоящим часам.
    clock.advance(1s);
    EXPECT_EQ(service->reap_now()->returned, 2u);
    EXPECT_EQ(run(*service, "STATUS 1").text, "pending in build");
    EXPECT_EQ(run(*service, "STATUS 2").text, "pending in build");
}

TEST(Reaper, RunsInBackground) {
    ManualClock clock;
    const auto service = taskq::testing::sharded_service(clock);
    service->set_lease_timeout(60s);
    for (const char* line : {"CREATE build", "SUBMIT build a", "POLL build"}) {
        ASSERT_TRUE(run(*service, line).ok) << line;
    }
    service->start_reaper(1ms);
    clock.advance(61s);
    EXPECT_TRUE(eventually([&] { return run(*service, "STATUS 1").text == "pending in build"; }));
}

// Ушедший воркер: GONE переносит срок его аренд на «сейчас», и ближайший
// проход сборщика находит их в начале индекса по сроку — без перебора аренд
// в самом сборщике.
TEST(Reaper, AbandonedLeasesComeBackOnTheNextPass) {
    ManualClock clock;
    const auto service = taskq::testing::sharded_service(clock);
    for (const char* line : {"CREATE build", "WORKER w1", "WORKER w2", "SUBMIT build a", "SUBMIT build b",
                             "POLL build w1", "POLL build w2", "GONE w1"}) {
        ASSERT_TRUE(run(*service, line).ok) << line;
    }
    EXPECT_EQ(run(*service, "STATUS 1").text, "leased by w1 (abandoned)");
    EXPECT_EQ(service->reap_now()->returned, 1u);
    EXPECT_EQ(run(*service, "STATUS 1").text, "pending in build");
    EXPECT_EQ(run(*service, "STATUS 2").text, "leased by w2");
    // Новый воркер с тем же именем своих аренд не теряет.
    ASSERT_TRUE(run(*service, "WORKER w1").ok);
    ASSERT_TRUE(run(*service, "POLL build w1").ok);
    ASSERT_TRUE(run(*service, "GONE w2").ok);
    EXPECT_EQ(service->reap_now()->returned, 1u);
    EXPECT_EQ(run(*service, "STATUS 1").text, "leased by w1");
}

TEST(Reaper, StopsAtOnceNotAfterItsPeriod) {
    // Период — час. Ожидание на condition_variable_any со stop_token
    // прерывается запросом остановки сразу; со sleep_for и флагом
    // деструктор ждал бы час.
    const auto started = std::chrono::steady_clock::now();
    {
        ManualClock clock;
        const auto service = taskq::testing::sharded_service(clock);
        service->start_reaper(1h);
        std::this_thread::sleep_for(10ms);
    }
    EXPECT_LT(std::chrono::steady_clock::now() - started, 5s);
}

// Balking: пока одна сборка идёт, вторая отказывается сразу — не ждёт и не
// запускается. Первую останавливает издатель на событии TaskReturned: он
// вызывается под замком шарда, посреди сборки.
TEST(Reaper, SecondReapWhileOneRunsBalks) {
    ManualClock clock;
    const auto gate = std::make_shared<Gate>();
    const auto service =
        taskq::testing::sharded_service(clock, 16, std::make_unique<GatePublisher<taskq::TaskReturned>>(gate));
    service->set_lease_timeout(1s);
    const std::string other = taskq::testing::queue_near(*service, "build", false);
    for (const std::string& line : {std::string("CREATE build"), "CREATE " + other, std::string("SUBMIT build a"),
                                   std::string("POLL build")}) {
        ASSERT_TRUE(run(*service, line).ok) << line;
    }
    clock.advance(2s);
    std::optional<taskq::Service::Reaped> first;
    {
        std::jthread reaping([&] { first = service->reap_now(); });
        gate->entered.acquire();   // первая сборка стоит посреди шарда
        const auto started = std::chrono::steady_clock::now();
        EXPECT_FALSE(service->reap_now().has_value());
        EXPECT_EQ(run(*service, "REAP").text, "OK, reap already running");
        EXPECT_LT(std::chrono::steady_clock::now() - started, 1s);   // не ждала
        // Чтение другого шарда в это время работает. SUBMIT туда встал бы:
        // издатель один на все шарды и вызывается под своим мьютексом, а его
        // держит стоящая сборка (docs/concurrency.md, «Издатель событий»).
        EXPECT_EQ(run(*service, "PEEK " + other).text, "(empty)");
        gate->open.release();
    }
    ASSERT_TRUE(first.has_value());
    EXPECT_EQ(first->returned, 1u);
    EXPECT_EQ(service->balked_reaps(), 2u);
    // Флаг опущен: следующая сборка снова идёт.
    EXPECT_TRUE(service->reap_now().has_value());
}

// PURGE отвечает сразу, а снимает задачи в своём потоке; итог — PURGED и
// future. Пока очистка стоит в шлюзе, вторая очистка той же очереди
// отказывается (Balking), а итог — «purging».
TEST(Purge, AnswersAtOnceAndCountsLater) {
    ManualClock clock;
    const auto gate = std::make_shared<Gate>();
    const auto service =
        taskq::testing::sharded_service(clock, 16, std::make_unique<GatePublisher<taskq::TaskCancelled>>(gate));
    for (const char* line : {"CREATE build", "SUBMIT build a", "SUBMIT build b", "SUBMIT build c"}) {
        ASSERT_TRUE(run(*service, line).ok) << line;
    }
    EXPECT_EQ(run(*service, "PURGED build").text, "no purge of build");
    std::future<std::size_t> purged = service->purge_async("build");
    ASSERT_TRUE(purged.valid());
    gate->entered.acquire();
    EXPECT_EQ(purged.wait_for(0s), std::future_status::timeout);
    EXPECT_EQ(run(*service, "PURGED build").text, "purging");
    EXPECT_EQ(run(*service, "PURGE build").text, "OK, purge of build already running");
    gate->open.release();
    EXPECT_EQ(purged.get(), 3u);
    EXPECT_EQ(run(*service, "PURGED build").text, "OK purged=3");
    EXPECT_EQ(run(*service, "STATUS 2").text, "cancelled");
    // Следующая очистка — снова можно.
    EXPECT_EQ(run(*service, "PURGE build").text, "OK, purging build");
    EXPECT_TRUE(eventually([&] { return run(*service, "PURGED build").text == "OK purged=0"; }));
}

TEST(Purge, UnknownQueueFailsAtOnce) {
    ManualClock clock;
    const auto service = taskq::testing::sharded_service(clock);
    EXPECT_THROW(static_cast<void>(service->purge_async("absent")), taskq::UnknownQueueError);
    EXPECT_FALSE(run(*service, "PURGE absent").ok);
}

// Сервис разрушается, пока очистка идёт: деструктор дожидается её потока,
// а не обрывает его.
TEST(Purge, DestructorWaitsForRunningPurge) {
    ManualClock clock;
    const auto gate = std::make_shared<Gate>();
    std::future<std::size_t> purged;
    std::jthread opener;
    {
        const auto service =
            taskq::testing::sharded_service(clock, 16, std::make_unique<GatePublisher<taskq::TaskCancelled>>(gate));
        ASSERT_TRUE(run(*service, "CREATE build").ok);
        ASSERT_TRUE(run(*service, "SUBMIT build a").ok);
        purged = service->purge_async("build");
        gate->entered.acquire();
        opener = std::jthread([&] {
            std::this_thread::sleep_for(20ms);
            gate->open.release();
        });
    }
    EXPECT_EQ(purged.get(), 1u);
}
