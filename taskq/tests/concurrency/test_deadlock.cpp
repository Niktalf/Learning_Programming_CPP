// Этап 11: взаимная блокировка на двух мьютексах и как её не допустить.
//
// MOVE и SUBMITBATCH затрагивают несколько шардов. Наивный захват — в
// порядке перечисления — с двумя потоками и встречным порядком очередей
// зависает навсегда. Исправленный (Sharded::with_shards) — захват в порядке
// номеров шардов — не зависает никогда. Сценарии — в дочернем процессе
// (child_process.hpp): зависание — ожидаемый результат одного из тестов, и
// тест его проверяет, не вешая ctest.

#include <gtest/gtest.h>

#include <chrono>
#include <cstddef>
#include <latch>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "child_process.hpp"
#include "support.hpp"
#include "taskq/sharded.hpp"

using namespace std::chrono_literals;
using taskq::testing::ManualClock;
using taskq::testing::Outcome;
using taskq::testing::run;

namespace {

// Наивный MOVE из шарда first в шард second: захватить первый, затем — не
// отпуская — второй. latch делает встречу детерминированной: оба потока
// сначала держат свой первый шард и только потом тянутся ко второму, — без
// него дедлок случался бы лишь иногда.
void naive_move(taskq::Sharded<int>& shards, std::size_t first, std::size_t second, std::latch& both_hold) {
    shards.with_shard(first, [&](int&) {
        both_hold.arrive_and_wait();
        shards.with_shard(second, [&](int&) {});
    });
}

// Два потока гоняют задачи навстречу друг другу: из a в b и из b в a, по
// rounds раз. Возвращает true, если все MOVE прошли.
[[nodiscard]] bool opposing_moves(taskq::Service& service, const std::string& a, const std::string& b,
                                  int rounds) {
    run(service, "CREATE " + a);
    run(service, "CREATE " + b);
    run(service, "SUBMIT " + a + " from-a");   // задача 1
    run(service, "SUBMIT " + b + " from-b");   // задача 2
    std::latch start(2);
    bool ok_one = true;
    bool ok_two = true;
    {
        std::jthread one([&] {
            start.arrive_and_wait();
            for (int i = 0; i < rounds; ++i) {
                ok_one = run(service, "MOVE 1 " + (i % 2 == 0 ? b : a)).ok && ok_one;
            }
        });
        std::jthread two([&] {
            start.arrive_and_wait();
            for (int i = 0; i < rounds; ++i) {
                ok_two = run(service, "MOVE 2 " + (i % 2 == 0 ? a : b)).ok && ok_two;
            }
        });
    }
    return ok_one && ok_two;
}

}  // namespace

TEST(Deadlock, NaiveEnumerationOrderHangsWithOpposingOrders) {
    const Outcome outcome = taskq::testing::run_in_child(
        [] {
            std::vector<int> two(2);
            taskq::Sharded<int> shards(std::move(two));
            std::latch both_hold(2);
            std::jthread one([&] { naive_move(shards, 0, 1, both_hold); });
            std::jthread other([&] { naive_move(shards, 1, 0, both_hold); });
            return true;   // сюда не дойти: деструкторы jthread ждут вечно
        },
        2s);
    EXPECT_EQ(outcome, Outcome::Hung);
}

// Настоящий MOVE через сервис, встречными потоками, много раз. С наивным
// with_shards этот тест зависает (история коммитов: «шаг 2» — тест
// зависает, следующий коммит — исправление); с захватом по номерам шардов
// — проходит.
TEST(Deadlock, OpposingMovesNeverHang) {
    const Outcome outcome = taskq::testing::run_in_child(
        [] {
            ManualClock clock;
            const auto service = taskq::testing::sharded_service(clock);
            const std::string a = "alpha";
            const std::string b = taskq::testing::queue_near(*service, a, false);
            return opposing_moves(*service, a, b, 20000);
        },
        60s);
    EXPECT_EQ(outcome, Outcome::Finished);
}

// Обе очереди в одном шарде: мьютекс один, и захватить его дважды — то же
// неопределённое поведение, что std::scoped_lock(m, m). with_shards убирает
// повторы, MOVE внутри шарда идёт одним захватом.
TEST(Deadlock, TwoQueuesInOneShardLockItOnce) {
    const Outcome outcome = taskq::testing::run_in_child(
        [] {
            ManualClock clock;
            const auto service = taskq::testing::sharded_service(clock);
            const std::string a = "alpha";
            const std::string b = taskq::testing::queue_near(*service, a, true);
            if (!opposing_moves(*service, a, b, 2000)) {
                return false;
            }
            // Пакет в две очереди одного шарда — тоже один захват.
            return run(*service, "SUBMITBATCH " + a + " x " + b + " y").ok;
        },
        30s);
    EXPECT_EQ(outcome, Outcome::Finished);
}

TEST(Deadlock, OpposingBatchesNeverHang) {
    const Outcome outcome = taskq::testing::run_in_child(
        [] {
            ManualClock clock;
            const auto service = taskq::testing::sharded_service(clock);
            const std::string a = "alpha";
            const std::string b = taskq::testing::queue_near(*service, a, false);
            run(*service, "CREATE " + a);
            run(*service, "CREATE " + b);
            std::latch start(2);
            bool ok = true;
            std::mutex ok_mutex;
            {
                std::jthread one([&] {
                    start.arrive_and_wait();
                    for (int i = 0; i < 5000; ++i) {
                        const bool done = run(*service, "SUBMITBATCH " + a + " x " + b + " y").ok;
                        const std::lock_guard lock(ok_mutex);
                        ok = ok && done;
                    }
                });
                std::jthread two([&] {
                    start.arrive_and_wait();
                    for (int i = 0; i < 5000; ++i) {
                        const bool done = run(*service, "SUBMITBATCH " + b + " y " + a + " x").ok;
                        const std::lock_guard lock(ok_mutex);
                        ok = ok && done;
                    }
                });
            }
            return ok;
        },
        60s);
    EXPECT_EQ(outcome, Outcome::Finished);
}
