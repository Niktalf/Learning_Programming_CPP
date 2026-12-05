// Этап 11: нагрузочный тест — 8 потоков, 100000 операций через Server::handle,
// и состояние согласовано. Под санитайзером потоков (пресет tsan) он же
// проверяет, что гонок данных нет.

#include <gtest/gtest.h>

#include <atomic>
#include <cstddef>
#include <format>
#include <string>
#include <thread>
#include <vector>

#include "kvs/server.hpp"
#include "kvs/sharded_store.hpp"
#include "kvs/thread_pool.hpp"
#include "memory_log.hpp"

namespace {

constexpr int threads = 8;
constexpr int total_operations = 100000;
constexpr int per_thread = total_operations / threads;

[[nodiscard]] kvs::ShardedStore shards(std::size_t count) {
    std::vector<kvs::Store> stores(count);
    return kvs::ShardedStore(std::move(stores));
}

[[nodiscard]] std::string get(kvs::Server& server, const std::string& key) {
    return server.handle("GET " + key).text;
}

}  // namespace

// Каждый поток делает свою смесь из пяти операций, и для каждой известно,
// каким должно стать итоговое состояние:
//   INCR shared        — общий счётчик: ровно total / 5 · ... увеличений, ни одно не потеряно;
//   INCR own:t         — свой счётчик потока;
//   RPUSH list:t i     — свой список: длина и порядок;
//   MSET a:t i b:t i   — пара ключей в разных шардах всегда равна;
//   GET a:t            — чтение во время записи других потоков.
TEST(Load, EightThreadsHundredThousandOperationsStayConsistent) {
    const kvs::testing::MemoryLog journal;
    kvs::Server server(shards(16), journal.sink());
    std::atomic<int> failures{0};
    {
        std::vector<std::jthread> workers;
        for (int t = 0; t < threads; ++t) {
            workers.emplace_back([&server, &failures, t] {
                for (int i = 0; i < per_thread; ++i) {
                    std::string line;
                    switch (i % 5) {
                    case 0: line = "INCR shared"; break;
                    case 1: line = std::format("INCR own:{}", t); break;
                    case 2: line = std::format("RPUSH list:{} {}", t, i); break;
                    case 3: line = std::format("MSET a:{} {} b:{} {}", t, i, t, i); break;
                    default: line = std::format("GET a:{}", t); break;
                    }
                    if (!server.handle(std::move(line)).ok && i % 5 != 4) {
                        failures.fetch_add(1);
                    }
                }
            });
        }
    }
    EXPECT_EQ(failures.load(), 0);
    const int each = per_thread / 5;
    EXPECT_EQ(get(server, "shared"), std::to_string(each * threads));   // ни одного потерянного INCR
    for (int t = 0; t < threads; ++t) {
        EXPECT_EQ(get(server, std::format("own:{}", t)), std::to_string(each));
        EXPECT_EQ(server.handle(std::format("LLEN list:{}", t)).text, std::to_string(each));
        EXPECT_EQ(get(server, std::format("a:{}", t)), get(server, std::format("b:{}", t)));
    }
    // Журнал: каждое изменение записано ровно один раз, и при
    // воспроизведении получается то же состояние.
    EXPECT_EQ(journal.records().size(), static_cast<std::size_t>(each * 4 * threads));
    kvs::Server restarted(shards(16), nullptr, &journal);
    EXPECT_EQ(get(restarted, "shared"), get(server, "shared"));
    for (int t = 0; t < threads; ++t) {
        EXPECT_EQ(restarted.handle(std::format("LRANGE list:{} 0 -1", t)).text,
                  server.handle(std::format("LRANGE list:{} 0 -1", t)).text);
    }
}

TEST(Load, SameKeyFromManyThreadsKeepsJournalOrder) {
    // Порядок записей одного ключа в журнале совпадает с порядком изменений
    // — поэтому запись в журнал идёт под замком шарда (call.hpp). Последнее
    // значение после воспроизведения — то же, что в памяти.
    const kvs::testing::MemoryLog journal;
    kvs::Server server(shards(4), journal.sink());
    {
        std::vector<std::jthread> workers;
        for (int t = 0; t < threads; ++t) {
            workers.emplace_back([&server, t] {
                for (int i = 0; i < 2000; ++i) {
                    static_cast<void>(server.handle(std::format("SET hot {}-{}", t, i)));
                }
            });
        }
    }
    const kvs::Server restarted(shards(4), nullptr, &journal);
    auto& replayed = const_cast<kvs::Server&>(restarted);
    EXPECT_EQ(get(replayed, "hot"), get(server, "hot"));
}

TEST(Load, CommandsThroughThePool) {
    kvs::Server server(shards(16));
    kvs::ThreadPool pool(threads);
    std::vector<std::future<kvs::Response>> answers;
    answers.reserve(10000);
    for (int i = 0; i < 10000; ++i) {
        answers.push_back(pool.submit([&server] { return server.handle("INCR n"); }));
    }
    for (auto& answer : answers) {
        EXPECT_TRUE(answer.get().ok);
    }
    EXPECT_EQ(get(server, "n"), "10000");
}
