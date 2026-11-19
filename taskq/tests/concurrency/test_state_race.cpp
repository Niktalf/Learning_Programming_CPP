// Этап 11: гонки на конечном автомате.
//
// Проверка состояния и его смена — одна операция под замком шарда задачи. Если
// разнести их, две проверки «задача Leased» успевают пройти раньше обеих
// смен, и задачу подтверждают дважды; или сборщик возвращает в очередь
// задачу, которую воркер только что подтвердил, и её выполнят ещё раз.

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <latch>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "support.hpp"
#include "taskq/errors.hpp"

using namespace std::chrono_literals;
using taskq::testing::ManualClock;
using taskq::testing::run;

namespace {

constexpr int rounds = 2000;

}  // namespace

// Два воркера одновременно подтверждают одну задачу: успешен ровно один, а
// второй получает «задача уже done» — не «задачи нет». Много раз подряд,
// с одновременным стартом обоих потоков.
TEST(StateRace, TwoAcksOneWins) {
    ManualClock clock;
    const auto service = taskq::testing::sharded_service(clock);
    run(*service, "CREATE build");
    for (int round = 0; round < rounds; ++round) {
        ASSERT_TRUE(run(*service, "SUBMIT build job").ok);
        const taskq::Response leased = run(*service, "POLL build");
        ASSERT_TRUE(leased.text.starts_with("id=")) << leased.text;
        const std::string id = leased.text.substr(3, leased.text.find(' ') - 3);

        std::latch start(2);
        taskq::Response first;
        taskq::Response second;
        {
            std::jthread one([&] {
                start.arrive_and_wait();
                first = run(*service, "ACK " + id);
            });
            std::jthread two([&] {
                start.arrive_and_wait();
                second = run(*service, "ACK " + id);
            });
        }
        ASSERT_NE(first.ok, second.ok) << "round " << round << ": " << first.text << " / " << second.text;
        const taskq::Response& loser = first.ok ? second : first;
        EXPECT_EQ(loser.text, "ERR task " + id + " is done, cannot become done (while executing ACK " + id + ")");
        EXPECT_EQ(run(*service, "STATUS " + id).text, "done");
    }
}

// Аренда истекла, сборщик вернул задачу, её забрал другой воркер — и тут
// приходит запоздалое подтверждение первого. Его нужно отклонить: задача
// выдана, но не ему. Без имени воркера ACK этого не различит.
TEST(StateRace, LateAckOfAnExpiredLeaseIsRejected) {
    ManualClock clock;
    const auto service = taskq::testing::sharded_service(clock);
    service->set_lease_timeout(30s);
    for (const char* line : {"CREATE build", "WORKER w1", "WORKER w2", "SUBMIT build job"}) {
        ASSERT_TRUE(run(*service, line).ok) << line;
    }
    ASSERT_EQ(run(*service, "POLL build w1").text, "id=1 job");
    clock.advance(31s);
    ASSERT_EQ(service->reap_now()->returned, 1u);
    // Пока задачу не выдали снова, запоздалый ACK отклоняет автомат.
    EXPECT_FALSE(run(*service, "ACK 1 w1").ok);
    ASSERT_EQ(run(*service, "POLL build w2").text, "id=1 job");
    EXPECT_EQ(run(*service, "ACK 1 w1").text,
              "ERR task 1 is no longer leased by w1 (now held by w2) (while executing ACK 1)");
    EXPECT_EQ(run(*service, "FAIL 1 w1").text,
              "ERR task 1 is no longer leased by w1 (now held by w2) (while executing FAIL 1)");
    EXPECT_EQ(run(*service, "STATUS 1").text, "leased by w2");
    EXPECT_TRUE(run(*service, "ACK 1 w2").ok);
    EXPECT_EQ(run(*service, "STATUS 1").text, "done");
}

// Тот же сценарий, но наперегонки: воркер подтверждает задачу в тот момент,
// когда сборщик возвращает её по истечении аренды. Исходов два, и оба
// корректны: успел ACK — задача done, сборщику возвращать нечего; успел
// сборщик — задача pending, ACK отклонён. Невозможен третий: ACK прошёл, а
// задача снова в очереди.
TEST(StateRace, AckRacingTheReaperHasOneOutcome) {
    ManualClock clock;
    const auto service = taskq::testing::sharded_service(clock);
    service->set_lease_timeout(1s);
    ASSERT_TRUE(run(*service, "CREATE build").ok);
    ASSERT_TRUE(run(*service, "WORKER w1").ok);
    int acked = 0;
    int returned = 0;
    for (int round = 0; round < rounds; ++round) {
        ASSERT_TRUE(run(*service, "SUBMIT build job").ok);
        const taskq::Response leased = run(*service, "POLL build w1");
        ASSERT_TRUE(leased.text.starts_with("id=")) << leased.text;
        const std::string id = leased.text.substr(3, leased.text.find(' ') - 3);
        clock.advance(2s);

        std::latch start(2);
        taskq::Response ack;
        std::size_t reaped = 0;
        {
            std::jthread worker([&] {
                start.arrive_and_wait();
                ack = run(*service, "ACK " + id + " w1");
            });
            std::jthread reaper([&] {
                start.arrive_and_wait();
                reaped = service->reap_now().value_or(taskq::Service::Reaped{}).returned;
            });
        }
        const std::string status = run(*service, "STATUS " + id).text;
        if (ack.ok) {
            EXPECT_EQ(reaped, 0u);
            EXPECT_EQ(status, "done");
            ++acked;
        } else {
            EXPECT_EQ(reaped, 1u);
            EXPECT_EQ(status, "pending in build");
            ++returned;
            // Задачу забирают и подтверждают снова — очередь пуста к
            // следующему раунду.
            ASSERT_TRUE(run(*service, "POLL build w1").ok);
            ASSERT_TRUE(run(*service, "ACK " + id + " w1").ok);
        }
    }
    EXPECT_EQ(acked + returned, rounds);
}

// Два воркера выбирают из одной очереди одновременно: каждый получает свою
// задачу, ни одна не выдана дважды.
TEST(StateRace, TwoPollsGetDifferentTasks) {
    ManualClock clock;
    const auto service = taskq::testing::sharded_service(clock);
    run(*service, "CREATE build");
    for (int round = 0; round < rounds; ++round) {
        ASSERT_TRUE(run(*service, "SUBMITBATCH build a build b").ok);
        std::latch start(2);
        std::string first;
        std::string second;
        {
            std::jthread one([&] {
                start.arrive_and_wait();
                first = run(*service, "POLL build").text;
            });
            std::jthread two([&] {
                start.arrive_and_wait();
                second = run(*service, "POLL build").text;
            });
        }
        ASSERT_TRUE(first.starts_with("id=")) << first;
        ASSERT_TRUE(second.starts_with("id=")) << second;
        EXPECT_NE(first, second);
    }
}
