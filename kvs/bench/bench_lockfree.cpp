// Этап 12: без блокировок против мьютекса, спин против мьютекса.
//
//   ./build-release/kvs_bench_lockfree
//
// Часть 1 — очередь задач: половина потоков кладёт, половина снимает, у
// каждого кладущего 200 000 значений. Сравниваются deque под std::mutex
// (очередь пула этапа 11), стек Трайбера (LockFreeStack, очередь пула этапа
// 12) и очередь Майкла–Скотта (MSQueue, звёздочка).
//
// Часть 2 — пул целиком: пул этапа 11 (deque под мьютексом, bench/mutex_pool.hpp)
// против пула этапа 12 (стек Трайбера и семафор). Поставить 100 000 пустых
// задач из нескольких потоков и дождаться всех.
//
// Часть 3 — замок вокруг секции разной длины: короткая (инкремент счётчика)
// и длинная (около микросекунды работы). std::mutex против SpinLock.
//
// Результаты и выводы — docs/benchmarks.md.

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <future>
#include <mutex>
#include <optional>
#include <print>
#include <thread>
#include <vector>

#include "kvs/lockfree.hpp"
#include "kvs/ms_queue.hpp"
#include "kvs/thread_pool.hpp"
#include "mutex_pool.hpp"

namespace {

constexpr std::size_t per_producer = 200000;
constexpr std::size_t capacity = 4096;
constexpr unsigned thread_counts[] = {2U, 4U, 8U};

// Очередь пула этапа 11 — та же форма, что у структур без блокировок.
class MutexQueue {
public:
    explicit MutexQueue(std::size_t) {}
    [[nodiscard]] bool push(std::uint64_t& value) {
        const std::lock_guard lock(mutex_);
        items_.push_back(value);
        return true;
    }
    [[nodiscard]] std::optional<std::uint64_t> pop() {
        const std::lock_guard lock(mutex_);
        if (items_.empty()) {
            return std::nullopt;
        }
        const std::uint64_t value = items_.front();
        items_.pop_front();
        return value;
    }

private:
    std::mutex mutex_;
    std::deque<std::uint64_t> items_;
};

// Миллионы переданных значений в секунду.
template <class Queue>
[[nodiscard]] double pass_through(unsigned threads) {
    Queue queue(capacity);
    const unsigned producers = threads / 2;
    std::atomic<std::size_t> remaining{producers * per_producer};
    const auto started = std::chrono::steady_clock::now();
    {
        std::vector<std::jthread> workers;
        for (unsigned p = 0; p < producers; ++p) {
            workers.emplace_back([&queue] {
                for (std::size_t i = 0; i < per_producer; ++i) {
                    std::uint64_t value = i;
                    while (!queue.push(value)) {
                        std::this_thread::yield();
                    }
                }
            });
        }
        for (unsigned c = 0; c < threads - producers; ++c) {
            workers.emplace_back([&queue, &remaining] {
                while (remaining.load(std::memory_order_relaxed) > 0) {
                    if (queue.pop()) {
                        remaining.fetch_sub(1, std::memory_order_relaxed);
                    }
                }
            });
        }
    }
    const std::chrono::duration<double> spent = std::chrono::steady_clock::now() - started;
    return static_cast<double>(producers * per_producer) / spent.count() / 1e6;
}

template <class Queue>
void queue_row(const char* name) {
    std::print("| {:<22} |", name);
    for (const unsigned threads : thread_counts) {
        std::print(" {:>6.2f} |", pass_through<Queue>(threads));
    }
    std::println("");
}

constexpr std::size_t pool_tasks = 100000;

// Тысячи задач в секунду: submitters потоков ставят поровну, пул из двух
// рабочих потоков.
template <class Pool>
[[nodiscard]] double pool_round(unsigned submitters) {
    const auto started = std::chrono::steady_clock::now();
    {
        Pool pool(2);
        std::vector<std::jthread> threads;
        for (unsigned t = 0; t < submitters; ++t) {
            threads.emplace_back([&pool, submitters] {
                std::vector<std::future<void>> done;
                done.reserve(pool_tasks / submitters);
                for (std::size_t i = 0; i < pool_tasks / submitters; ++i) {
                    done.push_back(pool.submit([] {}));
                }
                for (auto& future : done) {
                    future.get();
                }
            });
        }
    }
    const std::chrono::duration<double> spent = std::chrono::steady_clock::now() - started;
    return static_cast<double>(pool_tasks) / spent.count() / 1e3;
}

template <class Pool>
void pool_row(const char* name) {
    std::print("| {:<22} |", name);
    for (const unsigned submitters : {1U, 2U, 4U}) {
        std::print(" {:>6.0f} |", pool_round<Pool>(submitters));
    }
    std::println("");
}

// Работа внутри секции: work шагов, которые компилятор не выбросит.
[[nodiscard]] std::uint64_t busy(std::uint64_t seed, int work) {
    for (int i = 0; i < work; ++i) {
        seed = seed * 6364136223846793005ULL + 1442695040888963407ULL;
    }
    return seed;
}

constexpr std::size_t sections_per_thread = 200000;

// Миллионы секций в секунду.
template <class Lock>
[[nodiscard]] double sections(unsigned threads, int work) {
    Lock lock;
    std::uint64_t shared = 0;
    const auto started = std::chrono::steady_clock::now();
    {
        std::vector<std::jthread> workers;
        for (unsigned t = 0; t < threads; ++t) {
            workers.emplace_back([&] {
                for (std::size_t i = 0; i < sections_per_thread; ++i) {
                    const std::lock_guard guard(lock);
                    shared = busy(shared, work);
                }
            });
        }
    }
    const std::chrono::duration<double> spent = std::chrono::steady_clock::now() - started;
    if (shared == 1) {
        std::println("");   // не дать выбросить работу
    }
    return static_cast<double>(threads * sections_per_thread) / spent.count() / 1e6;
}

template <class Lock>
void lock_row(const char* name, const char* section, int work) {
    std::print("| {:<10} | {:<6} |", name, section);
    for (const unsigned threads : {1U, 2U, 4U, 8U}) {
        std::print(" {:>6.2f} |", sections<Lock>(threads, work));
    }
    std::println("");
}

}  // namespace

int main() {
    std::println("hardware threads: {}", std::thread::hardware_concurrency());
    std::println("part 1: millions of values/s, half of the threads push, half pop");
    std::println("| queue                  | 2      | 4      | 8      |");
    std::println("|------------------------|--------|--------|--------|");
    queue_row<MutexQueue>("deque + std::mutex");
    queue_row<kvs::LockFreeStack<std::uint64_t>>("Treiber stack");
    queue_row<kvs::MSQueue<std::uint64_t>>("Michael-Scott queue");

    std::println("");
    std::println("part 2: thousands of empty tasks/s through a pool of 2 workers");
    std::println("| pool                   | 1 sub  | 2 sub  | 4 sub  |");
    std::println("|------------------------|--------|--------|--------|");
    pool_row<kvs::bench::MutexPool>("stage 11: deque+mutex");
    pool_row<kvs::ThreadPool>("stage 12: Treiber stack");

    std::println("");
    std::println("part 3: millions of critical sections/s");
    std::println("| lock       | work   | 1      | 2      | 4      | 8      |");
    std::println("|------------|--------|--------|--------|--------|--------|");
    lock_row<std::mutex>("std::mutex", "short", 1);
    lock_row<kvs::SpinLock>("SpinLock", "short", 1);
    lock_row<std::mutex>("std::mutex", "long", 300);
    lock_row<kvs::SpinLock>("SpinLock", "long", 300);
}
