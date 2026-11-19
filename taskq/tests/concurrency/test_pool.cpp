// Этап 11: пул потоков — результат, исключение, корректное завершение.

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <future>
#include <latch>
#include <stdexcept>
#include <thread>
#include <vector>

#include "taskq/thread_pool.hpp"

using namespace std::chrono_literals;

TEST(Pool, DefaultSizeIsHardwareConcurrency) {
    const taskq::ThreadPool pool;
    EXPECT_EQ(pool.size(), taskq::ThreadPool::default_size());
    EXPECT_GE(pool.size(), 1u);
}

TEST(Pool, ResultAndExceptionGoThroughFuture) {
    taskq::ThreadPool pool(2);
    std::future<int> answer = pool.submit([] { return 6 * 7; });
    std::future<void> failure = pool.submit([] { throw std::runtime_error("boom"); });
    EXPECT_EQ(answer.get(), 42);
    EXPECT_THROW(failure.get(), std::runtime_error);
    // Рабочий поток пережил исключение задачи и берёт следующую.
    EXPECT_EQ(pool.submit([] { return 1; }).get(), 1);
}

TEST(Pool, ShutdownFinishesAcceptedTasksAndRefusesNew) {
    std::atomic<int> done{0};
    std::latch release(1);
    taskq::ThreadPool pool(2);
    std::vector<std::future<void>> accepted;
    for (int i = 0; i < 20; ++i) {
        accepted.push_back(pool.submit([&] {
            release.wait();
            std::this_thread::sleep_for(1ms);
            done.fetch_add(1);
        }));
    }
    release.count_down();
    pool.shutdown();
    EXPECT_EQ(done.load(), 20);   // все принятые доработаны, ни одна не брошена
    EXPECT_THROW(static_cast<void>(pool.submit([] {})), taskq::ThreadPool::PoolClosed);
    pool.shutdown();   // повторный вызов ничего не делает
}

TEST(Pool, TasksRunInParallel) {
    // Две задачи ждут друг друга: в пуле из одного потока они бы
    // не встретились никогда, в пуле из двух — встречаются.
    taskq::ThreadPool pool(2);
    std::latch both(2);
    auto first = pool.submit([&] { both.arrive_and_wait(); });
    auto second = pool.submit([&] { both.arrive_and_wait(); });
    EXPECT_EQ(first.wait_for(10s), std::future_status::ready);
    EXPECT_EQ(second.wait_for(10s), std::future_status::ready);
}
