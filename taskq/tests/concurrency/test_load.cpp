// Этап 11: нагрузочный тест — критерий готовности этапа.
//
// Восемь потоков, сто тысяч задач в шестнадцати очередях. Каждый поток
// ставит свою долю задач, выбирает задачи из случайных очередей от своего
// имени и подтверждает их; часть задач возвращает (RELEASE). Отдельный
// поток двигает часы так, что аренды истекают, а фоновый сборщик
// возвращает их в очереди, — и запоздалые подтверждения отклоняются.
//
// Проверяется главное свойство сервиса задач: ни одна задача не выполнена
// дважды (у каждой ровно одно успешное ACK) и ни одна не потеряна (в конце
// все задачи done, очереди и аренды пусты).

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <future>
#include <memory>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "memory_log.hpp"
#include "support.hpp"
#include "taskq/thread_pool.hpp"

using namespace std::chrono_literals;
using taskq::testing::ManualClock;
using taskq::testing::run;

namespace {

constexpr int threads = 8;
constexpr int total_tasks = 100000;
constexpr int per_thread = total_tasks / threads;
constexpr int queue_count = 16;

[[nodiscard]] std::string queue_name(int index) { return "q" + std::to_string(index); }

// Номер задачи из ответа POLL «id=N тело», 0 — очередь пуста.
[[nodiscard]] std::size_t leased_id(const std::string& reply) {
    if (!reply.starts_with("id=")) {
        return 0;
    }
    return std::stoull(reply.substr(3, reply.find(' ') - 3));
}

}  // namespace

TEST(Load, EightThreadsHundredThousandTasksNoneTwiceNoneLost) {
    ManualClock clock;
    const taskq::testing::MemoryLog journal;
    const auto service = taskq::testing::sharded_service(clock, 16, nullptr, journal.sink());
    service->set_lease_timeout(10s);
    for (int q = 0; q < queue_count; ++q) {
        ASSERT_TRUE(run(*service, "CREATE " + queue_name(q)).ok);
    }
    for (int t = 0; t < threads; ++t) {
        ASSERT_TRUE(run(*service, "WORKER w" + std::to_string(t)).ok);
    }
    // Успешные ACK по номеру задачи. Номера — с 1.
    std::vector<std::atomic<int>> acked(total_tasks + 1);
    std::atomic<int> producers_left{threads};
    std::atomic<std::size_t> rejected{0};

    service->start_reaper(1ms);
    {
        // Часы: раз в миллисекунду — плюс пять секунд. Аренда — десять:
        // задача, которую воркер держит дольше пары миллисекунд, может
        // истечь, и сборщик её вернёт.
        std::jthread ticker([&](std::stop_token stop) {
            while (!stop.stop_requested()) {
                clock.advance(5s);
                std::this_thread::sleep_for(1ms);
            }
        });
        std::vector<std::jthread> workers;
        for (int t = 0; t < threads; ++t) {
            workers.emplace_back([&, t] {
                const std::string worker = "w" + std::to_string(t);
                std::mt19937 random(20261119 + t);
                std::uniform_int_distribution<int> pick(0, queue_count - 1);
                std::uniform_int_distribution<int> percent(0, 99);
                int submitted = 0;
                std::vector<std::size_t> held;   // выданные этому воркеру, ещё не подтверждённые
                while (true) {
                    if (submitted < per_thread) {
                        ASSERT_TRUE(run(*service, "SUBMIT " + queue_name(pick(random)) + " job").ok);
                        if (++submitted == per_thread) {
                            --producers_left;
                        }
                    }
                    const std::size_t id = leased_id(run(*service, "POLL " + queue_name(pick(random)) + " " + worker).text);
                    if (id != 0) {
                        held.push_back(id);
                    }
                    if (held.size() >= 4 || (id == 0 && !held.empty())) {
                        const std::size_t task = held.back();
                        held.pop_back();
                        const std::string command = percent(random) < 10 ? "RELEASE " : "ACK ";
                        const taskq::Response reply = run(*service, command + std::to_string(task) + " " + worker);
                        if (!reply.ok) {
                            ++rejected;   // аренда истекла и ушла сборщику или другому воркеру
                        } else if (command == "ACK ") {
                            acked[task].fetch_add(1);
                        }
                    }
                    if (submitted == per_thread && producers_left.load() == 0 && held.empty() && id == 0) {
                        // Выданные кому-то задачи вернёт сборщик; закончить,
                        // когда все очереди пусты при пустых руках.
                        bool all_empty = true;
                        for (int q = 0; q < queue_count && all_empty; ++q) {
                            all_empty = run(*service, "PEEK " + queue_name(q)).text == "(empty)";
                        }
                        if (all_empty) {
                            break;
                        }
                    }
                }
            });
        }
    }
    // Хвост: аренды, брошенные воркерами на выходе, истекают и возвращаются;
    // их добирает и подтверждает поток теста.
    for (int pass = 0; pass < 100; ++pass) {
        clock.advance(20s);
        static_cast<void>(service->reap_now());
        bool drained = true;
        for (int q = 0; q < queue_count; ++q) {
            for (std::size_t id = leased_id(run(*service, "POLL " + queue_name(q)).text); id != 0;
                 id = leased_id(run(*service, "POLL " + queue_name(q)).text)) {
                drained = false;
                if (run(*service, "ACK " + std::to_string(id)).ok) {
                    acked[id].fetch_add(1);
                }
            }
        }
        if (drained) {
            break;
        }
    }

    int twice = 0;
    int lost = 0;
    for (int id = 1; id <= total_tasks; ++id) {
        const int count = acked[static_cast<std::size_t>(id)].load();
        twice += count > 1 ? 1 : 0;
        lost += count == 0 ? 1 : 0;
        if (count != 1) {
            ADD_FAILURE() << "task " << id << " acknowledged " << count << " times, status "
                          << run(*service, "STATUS " + std::to_string(id)).text;
            if (twice + lost > 10) {
                break;
            }
        }
    }
    EXPECT_EQ(twice, 0);
    EXPECT_EQ(lost, 0);
    EXPECT_EQ(run(*service, "STATUS " + std::to_string(total_tasks)).text, "done");
    EXPECT_FALSE(run(*service, "STATUS " + std::to_string(total_tasks + 1)).ok);
    // Сколько подтверждений отклонено: каждое — аренда, отнятая сборщиком.
    // Ноль значил бы, что тест не проверил ничего, кроме счастливого пути.
    EXPECT_GT(rejected.load(), 0u);
    // Журнал: у каждой задачи последняя запись — leased -> done.
    std::vector<std::string> last(total_tasks + 1);
    for (const std::string& record : journal.records()) {
        const std::size_t tab = record.find('\t');
        last[std::stoull(record.substr(0, tab))] = record.substr(tab + 1);
    }
    for (int id = 1; id <= total_tasks; ++id) {
        ASSERT_EQ(last[static_cast<std::size_t>(id)], "leased\tdone") << "task " << id;
    }
}

// Переходы одной задачи ложатся в журнал в том порядке, в каком случились:
// запись — под замком шарда задачи. Из многих потоков, наперегонки, задачу
// выдают, возвращают и снова выдают; журнал переходов каждой задачи —
// правильная цепочка автомата: каждый переход начинается из того
// состояния, в котором закончился предыдущий.
TEST(Load, JournalOfEachTaskIsAValidChain) {
    ManualClock clock;
    const taskq::testing::MemoryLog journal;
    const auto service = taskq::testing::sharded_service(clock, 16, nullptr, journal.sink());
    ASSERT_TRUE(run(*service, "CREATE build").ok);
    ASSERT_TRUE(run(*service, "SUBMITBATCH build a build b build c build d").ok);
    {
        std::vector<std::jthread> workers;
        for (int t = 0; t < threads; ++t) {
            workers.emplace_back([&] {
                for (int i = 0; i < 2000; ++i) {
                    const std::size_t id = leased_id(run(*service, "POLL build").text);
                    if (id != 0) {
                        ASSERT_TRUE(run(*service, "RELEASE " + std::to_string(id)).ok);
                    }
                }
            });
        }
    }
    std::vector<std::string> state(5, "-");
    for (const std::string& record : journal.records()) {
        const std::size_t first_tab = record.find('\t');
        const std::size_t second_tab = record.find('\t', first_tab + 1);
        const std::size_t id = std::stoull(record.substr(0, first_tab));
        ASSERT_EQ(record.substr(first_tab + 1, second_tab - first_tab - 1), state[id]) << record;
        state[id] = record.substr(second_tab + 1);
    }
}

// Команды идут через пул потоков — так, как их исполняет консольный клиент.
TEST(Load, CommandsThroughThePool) {
    ManualClock clock;
    const auto service = taskq::testing::sharded_service(clock);
    ASSERT_TRUE(run(*service, "CREATE build").ok);
    std::vector<std::future<taskq::Response>> replies;
    {
        taskq::ThreadPool pool(4);
        for (int i = 0; i < 1000; ++i) {
            replies.push_back(pool.submit([&service] { return run(*service, "SUBMIT build job"); }));
        }
    }
    for (auto& reply : replies) {
        EXPECT_TRUE(reply.get().ok);
    }
    EXPECT_EQ(run(*service, "STATUS 1000").text, "pending in build");
    EXPECT_FALSE(run(*service, "STATUS 1001").ok);
}
