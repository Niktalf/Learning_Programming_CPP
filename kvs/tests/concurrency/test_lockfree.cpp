// Этап 12: структуры без блокировок — стек Трайбера, очередь Майкла–Скотта,
// спин-блокировка — и проблема ABA на стеке без счётчика версий.

#include <gtest/gtest.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <future>
#include <latch>
#include <mutex>
#include <optional>
#include <semaphore>
#include <set>
#include <thread>
#include <vector>

#include "kvs/lockfree.hpp"
#include "kvs/ms_queue.hpp"
#include "kvs/thread_pool.hpp"

namespace {

constexpr int producers = 4;
constexpr int per_producer = 50000;

// Значение несёт номер производителя и порядковый номер у него: так видно и
// потерю, и повтор, и порядок одного производителя.
[[nodiscard]] std::uint64_t tag(int producer, int index) {
    return (static_cast<std::uint64_t>(producer) << 32) | static_cast<std::uint32_t>(index);
}

// Много производителей и много потребителей; всё снятое собирается и
// проверяется. Queue — LockFreeStack или MSQueue.
template <class Queue>
[[nodiscard]] std::vector<std::vector<std::uint64_t>> exchange_through(Queue& queue) {
    std::atomic<int> remaining{producers * per_producer};
    std::vector<std::vector<std::uint64_t>> seen(producers);   // по потребителю
    {
        std::latch start(2 * producers);
        std::vector<std::jthread> threads;
        for (int p = 0; p < producers; ++p) {
            threads.emplace_back([&, p] {
                start.arrive_and_wait();
                for (int i = 0; i < per_producer; ++i) {
                    std::uint64_t value = tag(p, i);
                    while (!queue.push(value)) {
                        std::this_thread::yield();   // полно — подождать потребителей
                    }
                }
            });
        }
        for (int c = 0; c < producers; ++c) {
            threads.emplace_back([&, c] {
                start.arrive_and_wait();
                while (remaining.load() > 0) {
                    if (const std::optional<std::uint64_t> value = queue.pop()) {
                        seen[static_cast<std::size_t>(c)].push_back(*value);
                        remaining.fetch_sub(1);
                    }
                }
            });
        }
    }
    return seen;
}

void expect_each_exactly_once(const std::vector<std::vector<std::uint64_t>>& seen) {
    std::set<std::uint64_t> all;
    std::size_t total = 0;
    for (const auto& part : seen) {
        total += part.size();
        all.insert(part.begin(), part.end());
    }
    EXPECT_EQ(total, static_cast<std::size_t>(producers * per_producer));
    EXPECT_EQ(all.size(), total) << "a value was popped twice";
}

}  // namespace

TEST(LockFreeStack, LifoAndBoundedCapacity) {
    kvs::LockFreeStack<int> stack(3);
    for (int value : {1, 2, 3}) {
        ASSERT_TRUE(stack.push(value));
    }
    int extra = 4;
    EXPECT_FALSE(stack.push(extra));   // ячеек нет — отказ, значение не тронуто
    EXPECT_EQ(extra, 4);
    EXPECT_EQ(stack.pop(), 3);
    EXPECT_EQ(stack.pop(), 2);
    EXPECT_TRUE(stack.push(extra));
    EXPECT_EQ(stack.pop(), 4);
    EXPECT_EQ(stack.pop(), 1);
    EXPECT_EQ(stack.pop(), std::nullopt);
}

TEST(LockFreeStack, ManyProducersManyConsumersLoseNothing) {
    kvs::LockFreeStack<std::uint64_t> stack(1024);
    expect_each_exactly_once(exchange_through(stack));
}

TEST(MSQueue, FifoAndBoundedCapacity) {
    kvs::MSQueue<int> queue(3);
    for (int value : {1, 2, 3}) {
        ASSERT_TRUE(queue.push(value));
    }
    int extra = 4;
    EXPECT_FALSE(queue.push(extra));
    EXPECT_EQ(queue.pop(), 1);
    EXPECT_TRUE(queue.push(extra));
    EXPECT_EQ(queue.pop(), 2);
    EXPECT_EQ(queue.pop(), 3);
    EXPECT_EQ(queue.pop(), 4);
    EXPECT_EQ(queue.pop(), std::nullopt);
}

// FIFO под нагрузкой: у каждого потребителя значения одного производителя
// идут в порядке постановки — у стека это не так.
TEST(MSQueue, ManyProducersManyConsumersKeepPerProducerOrder) {
    kvs::MSQueue<std::uint64_t> queue(1024);
    const auto seen = exchange_through(queue);
    expect_each_exactly_once(seen);
    for (const auto& part : seen) {
        std::vector<std::int64_t> last(producers, -1);
        for (const std::uint64_t value : part) {
            const auto producer = static_cast<std::size_t>(value >> 32);
            const auto index = static_cast<std::int64_t>(value & 0xFFFFFFFFU);
            EXPECT_GT(index, last[producer]) << "out of order for producer " << producer;
            last[producer] = index;
        }
    }
}

TEST(SpinLock, ProtectsACounterAcrossThreads) {
    kvs::SpinLock lock;
    long counter = 0;
    {
        std::vector<std::jthread> threads;
        for (int t = 0; t < 4; ++t) {
            threads.emplace_back([&] {
                for (int i = 0; i < 100000; ++i) {
                    const std::lock_guard guard(lock);
                    ++counter;
                }
            });
        }
    }
    EXPECT_EQ(counter, 400000);
}

// --- ABA ------------------------------------------------------------------
//
// Стек номеров ячеек: вершина 0, под ней 1, под ней 2. Поток T1 начинает
// снятие: читает вершину (0) и её next (1) — и тут его останавливают.
// Основной поток снимает 0, снимает 1 и возвращает 0. Вершина снова 0 —
// значение совпало, — но структура другая: под 0 теперь 2, а 1 у основного
// потока на руках. T1 продолжает и сравнивает вершину с прочитанной.
//
// Без версии сравнение проходит, и вершиной становится 1 — ячейка, которой в
// стеке нет: следующее снятие отдаст её второй раз. С версией вершина «0 в
// версии 3» не равна прочитанной «0 в версии 0», обмен проваливается, T1
// перечитывает и снимает 0 честно.

namespace {

// Крючок: в первый раз останавливает поток между чтением вершины и обменом.
struct PauseOnce {
    static inline std::binary_semaphore* read = nullptr;
    static inline std::binary_semaphore* go = nullptr;
    static inline std::atomic<bool> armed{false};
    static void before_cas() noexcept {
        if (armed.exchange(false)) {
            read->release();
            go->acquire();
        }
    }
};

// Сценарий выше; возвращает, что снимет следующее take() после T1.
template <bool Versioned>
[[nodiscard]] std::pair<std::uint32_t, std::uint32_t> aba_scenario() {
    kvs::IndexStack<Versioned, PauseOnce> stack(3);
    stack.put(2);
    stack.put(1);
    stack.put(0);   // вершина 0 -> 1 -> 2

    std::binary_semaphore read{0};
    std::binary_semaphore go{0};
    PauseOnce::read = &read;
    PauseOnce::go = &go;
    PauseOnce::armed = true;

    std::uint32_t taken_by_t1 = 0;
    std::jthread t1([&] { taken_by_t1 = stack.take(); });
    read.acquire();   // T1 прочитал вершину 0 и next 1 и стоит

    const std::uint32_t a = stack.take();   // 0
    const std::uint32_t b = stack.take();   // 1 — теперь у основного потока
    EXPECT_EQ(a, 0U);
    EXPECT_EQ(b, 1U);
    stack.put(a);   // вершина снова 0, но под ней 2

    go.release();
    t1.join();
    return {taken_by_t1, stack.take()};
}

}  // namespace

TEST(Aba, UnversionedStackHandsOutACellItNoLongerHas) {
    const auto [t1, next] = aba_scenario<false>();
    EXPECT_EQ(t1, 0U);
    // Вершиной стала ячейка 1 — она у основного потока. Стек отдаёт её
    // второй раз: два владельца одной ячейки, а ячейка 2 потеряна.
    EXPECT_EQ(next, 1U);
}

TEST(Aba, VersionCounterRejectsTheStaleExchange) {
    const auto [t1, next] = aba_scenario<true>();
    EXPECT_EQ(t1, 0U);     // T1 перечитал вершину и снял 0 честно
    EXPECT_EQ(next, 2U);   // под 0 была 2, и она на месте
}

// --- Пул на стеке без блокировок -------------------------------------------

TEST(LockFreePool, ManySubmittersAllTasksRun) {
    std::atomic<int> ran{0};
    {
        kvs::ThreadPool pool(4, 64);   // маленькая ёмкость: submit упирается в полный стек и ждёт
        std::vector<std::jthread> submitters;
        for (int t = 0; t < 8; ++t) {
            submitters.emplace_back([&] {
                std::vector<std::future<void>> done;
                for (int i = 0; i < 5000; ++i) {
                    done.push_back(pool.submit([&ran] { ran.fetch_add(1); }));
                }
                for (auto& future : done) {
                    future.get();
                }
            });
        }
    }
    EXPECT_EQ(ran.load(), 40000);
}

// Закрытие наперегонки с постановкой: каждая задача либо отвергнута
// (PoolClosed), либо выполнена. Третьего — принятой и потерянной, с
// broken_promise в future, — нет.
TEST(LockFreePool, ShutdownRacingSubmitLosesNothing) {
    for (int round = 0; round < 200; ++round) {
        std::atomic<int> accepted{0};
        std::atomic<int> ran{0};
        std::atomic<int> broken{0};
        {
            kvs::ThreadPool pool(2);
            std::jthread submitter([&] {
                for (int i = 0; i < 200; ++i) {
                    try {
                        std::future<void> done = pool.submit([&ran] { ran.fetch_add(1); });
                        accepted.fetch_add(1);
                        try {
                            done.get();
                        } catch (const std::future_error&) {
                            broken.fetch_add(1);
                        }
                    } catch (const kvs::ThreadPool::PoolClosed&) {
                        return;
                    }
                }
            });
            std::this_thread::yield();
            pool.shutdown();
        }
        EXPECT_EQ(broken.load(), 0);
        EXPECT_EQ(ran.load(), accepted.load());
    }
}
