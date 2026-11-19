// Этап 11: пропускная способность в зависимости от числа потоков.
//
//   ./build-release/taskq_bench_shards
//
// Часть 1 — хранилище очередей напрямую, без разбора команд: меряется
// синхронизация. Три устройства одних и тех же 64 очередей:
//   - global: один шард, то есть все очереди под одним мьютексом;
//   - shards: 16 шардов, у каждого std::mutex — так работает сервис;
//   - shared: 16 шардов, у каждого std::shared_mutex — звёздочка этапа.
// Два профиля:
//   - list95: 95 % LIST (страница из десяти задач, строки ответа — под
//     замком), 5 % постановок; длинная читающая секция;
//   - status95: 95 % STATUS (в какой очереди задача — один поиск в индексе
//     по номеру), 5 % постановок; короткая читающая секция;
//   - writes: постановка и выдача с вершины, только записи.
//
// Часть 2 — сервис целиком, команда за командой через handle: цикл SUBMIT,
// POLL, ACK, каждый поток — в своей очереди. ACK приходит с номером задачи и
// идёт через индекс «номер → шард» (TaskDirectory). Сравниваются один шард
// и 16, а при 16 шардах — индекс из одной полосы (один мьютекс на всех) и из
// 64.
//
// Результаты и выводы — docs/benchmarks.md.

#include <atomic>
#include <chrono>
#include <cstddef>
#include <format>
#include <memory>
#include <mutex>
#include <print>
#include <random>
#include <shared_mutex>
#include <string>
#include <thread>
#include <vector>

#include "taskq/compose.hpp"
#include "taskq/handler.hpp"
#include "taskq/sharded.hpp"
#include "taskq/task_store.hpp"

namespace {

constexpr std::size_t queue_count = 64;
constexpr std::size_t tasks_per_queue = 200;
constexpr std::size_t operations_per_thread = 200000;
constexpr std::size_t cycles_per_thread = 30000;
constexpr unsigned thread_counts[] = {1U, 2U, 4U, 8U};

const std::vector<std::string>& queues() {
    static const std::vector<std::string> all = [] {
        std::vector<std::string> made;
        for (std::size_t i = 0; i < queue_count; ++i) {
            made.push_back("queue-" + std::to_string(i));
        }
        return made;
    }();
    return all;
}

template <class Mutex>
using Stores = taskq::Sharded<taskq::TaskStore, Mutex>;

// 64 очереди по 200 задач. Номера задач — общий счётчик: индекс по номеру
// у каждого шарда свой, но номер одной задачи не должен повториться.
template <class Mutex>
[[nodiscard]] std::unique_ptr<Stores<Mutex>> filled(std::size_t shards, std::atomic<taskq::TaskId>& ids) {
    std::vector<taskq::TaskStore> stores;
    for (std::size_t i = 0; i < shards; ++i) {
        stores.emplace_back(taskq::EngineKind::Std);
    }
    auto made = std::make_unique<Stores<Mutex>>(std::move(stores));
    for (const std::string& queue : queues()) {
        made->with_shard(made->shard_of(queue), [&](taskq::TaskStore& store) {
            store.create_queue(queue);
            for (std::size_t i = 0; i < tasks_per_queue; ++i) {
                store.submit(queue, taskq::Task(ids++, "make target-" + std::to_string(i), static_cast<int>(i % 10)));
            }
        });
    }
    return made;
}

enum class Profile { List95, Status95, Writes };

[[nodiscard]] const char* name(Profile profile) {
    switch (profile) {
        case Profile::List95:
            return "list95";
        case Profile::Status95:
            return "status95";
        case Profile::Writes:
            return "writes";
    }
    return "?";
}

// Миллионы операций в секунду при threads потоках.
template <class Mutex>
[[nodiscard]] double run(Stores<Mutex>& stores, std::atomic<taskq::TaskId>& ids, unsigned threads,
                         Profile profile) {
    const taskq::TaskId known = ids.load();   // номера 1..known-1 уже стоят в очередях
    const auto started = std::chrono::steady_clock::now();
    {
        std::vector<std::jthread> workers;
        for (unsigned t = 0; t < threads; ++t) {
            workers.emplace_back([&, t] {
                std::mt19937_64 random(20261119 + t);
                std::uniform_int_distribution<std::size_t> pick(0, queue_count - 1);
                std::uniform_int_distribution<taskq::TaskId> any(1, known - 1);
                std::uniform_int_distribution<int> percent(0, 99);
                std::size_t seen = 0;
                for (std::size_t i = 0; i < operations_per_thread; ++i) {
                    const std::string& queue = queues()[pick(random)];
                    const std::size_t shard = stores.shard_of(queue);
                    const bool read = profile != Profile::Writes && percent(random) < 95;
                    if (read && profile == Profile::List95) {
                        seen += stores.with_shard_shared(shard, [&](const taskq::TaskStore& store) {
                            const auto page = store.list_page(queue, 0, [](const taskq::Task&) { return true; }, 10,
                                                              std::nullopt);
                            std::size_t length = 0;
                            for (const taskq::Task& task : page.tasks) {
                                length += std::format("id={} prio={} {}", task.id(), task.priority(),
                                                      task.to_string())
                                              .size();
                            }
                            return length;
                        });
                    } else if (read) {
                        // STATUS: номер задачи — случайный, шард — тот, где её
                        // нет почти наверняка; это и есть короткое чтение.
                        const taskq::TaskId id = any(random);
                        seen += stores.with_shard_shared(shard, [&](const taskq::TaskStore& store) {
                            return store.queue_of(id).has_value() ? 1U : 0U;
                        });
                    } else {
                        stores.with_shard(shard, [&](taskq::TaskStore& store) {
                            store.submit(queue, taskq::Task(ids++, "make again", 5));
                            if (profile == Profile::Writes) {
                                static_cast<void>(store.take(queue));
                            }
                        });
                    }
                }
                if (seen == 1) {
                    std::println("");   // не дать компилятору выбросить чтения
                }
            });
        }
    }
    const std::chrono::duration<double> spent = std::chrono::steady_clock::now() - started;
    return static_cast<double>(operations_per_thread) * threads / spent.count() / 1e6;
}

template <class Mutex>
void row(const char* store_name, std::size_t shards, Profile profile) {
    std::print("| {:<7} | {:<8} |", store_name, name(profile));
    for (const unsigned threads : thread_counts) {
        std::atomic<taskq::TaskId> ids{1};
        const auto stores = filled<Mutex>(shards, ids);
        std::print(" {:>6.2f} |", run(*stores, ids, threads, profile));
    }
    std::println("");
}

// Часть 2: тысячи циклов SUBMIT–POLL–ACK в секунду через сервис.
[[nodiscard]] double cycles(std::size_t shards, std::size_t stripes, unsigned threads) {
    taskq::Config config;
    config.shards = shards;
    config.stripes = stripes;
    config.reap_period.reset();
    const std::unique_ptr<taskq::Service> service = taskq::make_service(config);
    for (unsigned t = 0; t < threads; ++t) {
        static_cast<void>(taskq::handle(*service, "CREATE own-" + std::to_string(t)));
    }
    const auto started = std::chrono::steady_clock::now();
    {
        std::vector<std::jthread> workers;
        for (unsigned t = 0; t < threads; ++t) {
            workers.emplace_back([&, t] {
                const std::string queue = "own-" + std::to_string(t);
                const std::string submit = "SUBMIT " + queue + " job";
                const std::string poll = "POLL " + queue;
                for (std::size_t i = 0; i < cycles_per_thread; ++i) {
                    static_cast<void>(taskq::handle(*service, submit));
                    const std::string leased = taskq::handle(*service, poll).text;
                    static_cast<void>(taskq::handle(*service, "ACK " + leased.substr(3, leased.find(' ') - 3)));
                }
            });
        }
    }
    const std::chrono::duration<double> spent = std::chrono::steady_clock::now() - started;
    return static_cast<double>(cycles_per_thread) * threads / spent.count() / 1e3;
}

void cycle_row(const char* label, std::size_t shards, std::size_t stripes) {
    std::print("| {:<22} |", label);
    for (const unsigned threads : thread_counts) {
        std::print(" {:>6.1f} |", cycles(shards, stripes, threads));
    }
    std::println("");
}

}  // namespace

int main() {
    std::println("hardware threads: {}", std::thread::hardware_concurrency());
    std::println("part 1: Mops/s, {} operations per thread, {} queues x {} tasks", operations_per_thread,
                 queue_count, tasks_per_queue);
    std::println("| store   | profile  | 1      | 2      | 4      | 8      |");
    std::println("|---------|----------|--------|--------|--------|--------|");
    for (const Profile profile : {Profile::List95, Profile::Status95, Profile::Writes}) {
        row<std::mutex>("global", 1, profile);
        row<std::mutex>("shards", 16, profile);
        row<std::shared_mutex>("shared", 16, profile);
    }

    std::println("");
    std::println("part 2: thousands of SUBMIT-POLL-ACK cycles/s through handle, {} per thread", cycles_per_thread);
    std::println("| service                | 1      | 2      | 4      | 8      |");
    std::println("|------------------------|--------|--------|--------|--------|");
    cycle_row("1 shard", 1, 64);
    cycle_row("16 shards, 1 stripe", 16, 1);
    cycle_row("16 shards, 64 stripes", 16, 64);
}
