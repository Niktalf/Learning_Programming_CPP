// Этап 11: нагрузочный тест — 8 потоков, 100000 сообщений через
// Server::handle, и состояние согласовано. Под санитайзером потоков (пресет
// tsan) он же проверяет, что гонок данных нет.

#include <gtest/gtest.h>

#include <atomic>
#include <cstddef>
#include <format>
#include <future>
#include <algorithm>
#include <string>
#include <thread>
#include <vector>

#include "chat/server.hpp"
#include "chat/thread_pool.hpp"
#include "memory_log.hpp"

namespace {

constexpr int threads = 8;
constexpr int total_messages = 100000;
constexpr int per_thread = total_messages / threads;
constexpr std::size_t capacity = 100000;   // история вмещает все сообщения теста

[[nodiscard]] std::vector<chat::ChatStore> shards(std::size_t count) {
    std::vector<chat::ChatStore> stores;
    for (std::size_t i = 0; i < count; ++i) {
        stores.emplace_back(capacity);
    }
    return stores;
}

}  // namespace

// Восемь пользователей, у каждого своя комната и одна общая. Каждый поток
// пишет сообщения в смеси: в свою комнату, в общую и рассылкой в обе; читает
// историю общей. Итог известен заранее:
//   своя комната — ровно её сообщения, по порядку (номера растут);
//   общая — сумма по всем потокам, ни одного потерянного;
//   рассылка — по сообщению в каждую из двух комнат, с одним номером;
//   журнал — ровно одна запись на отправку.
TEST(Load, EightThreadsHundredThousandMessagesStayConsistent) {
    const chat::testing::MemoryLog journal;
    chat::Server server(shards(16), chat::ChatStore(capacity), journal.sink());
    std::vector<chat::Session> sessions;
    for (int t = 0; t < threads; ++t) {
        sessions.push_back(server.login(std::format("user{}", t)));
        ASSERT_TRUE(server.handle(sessions.back(), "/join #all").ok);
        ASSERT_TRUE(server.handle(sessions.back(), std::format("/join #own{}", t)).ok);
    }
    std::atomic<int> failures{0};
    {
        std::vector<std::jthread> workers;
        for (int t = 0; t < threads; ++t) {
            workers.emplace_back([&, t] {
                chat::Session& me = sessions[static_cast<std::size_t>(t)];
                for (int i = 0; i < per_thread; ++i) {
                    std::string line;
                    switch (i % 4) {
                    case 0: line = std::format("/msg #own{} {}", t, i); break;
                    case 1: line = std::format("/msg #all {}", i); break;
                    case 2: line = std::format("/msg #own{},#all both {}", t, i); break;
                    default: line = "/history #all 3"; break;
                    }
                    if (!server.handle(me, std::move(line)).ok) {
                        failures.fetch_add(1);
                    }
                }
            });
        }
    }
    EXPECT_EQ(failures.load(), 0);
    const int each = per_thread / 4;
    // В общей: вход каждого (уведомление) + по each от «#all» и от рассылки.
    EXPECT_EQ(server.chat().history_size("#all"), static_cast<std::size_t>(threads * (1 + 2 * each)));
    for (int t = 0; t < threads; ++t) {
        EXPECT_EQ(server.chat().history_size(std::format("#own{}", t)), static_cast<std::size_t>(1 + 2 * each));
    }
    // Журнал: ровно одна запись на отправку, вход в комнату не пишется.
    EXPECT_EQ(journal.records().size(), static_cast<std::size_t>(threads * 3 * each));
}

TEST(Load, OneRoomFromManyThreadsKeepsJournalOrder) {
    // Порядок сообщений комнаты в журнале совпадает с порядком в её истории
    // — поэтому запись в журнал идёт под замком шарда (commands.hpp).
    const chat::testing::MemoryLog journal;
    chat::Server server(shards(4), chat::ChatStore(capacity), journal.sink());
    std::vector<chat::Session> sessions;
    for (int t = 0; t < threads; ++t) {
        sessions.push_back(server.login(std::format("user{}", t)));
        ASSERT_TRUE(server.handle(sessions.back(), "/join #hot").ok);
    }
    {
        std::vector<std::jthread> workers;
        for (int t = 0; t < threads; ++t) {
            workers.emplace_back([&, t] {
                for (int i = 0; i < 1000; ++i) {
                    static_cast<void>(server.handle(sessions[static_cast<std::size_t>(t)], std::format("/msg #hot {}-{}", t, i)));
                }
            });
        }
    }
    // Последние сообщения истории — те же и в том же порядке, что последние
    // записи журнала.
    const std::string last = server.handle(sessions[0], "/history #hot 5").text;
    for (std::size_t k = 0; k < 5; ++k) {
        const std::string& record = journal.records()[journal.records().size() - 5 + k];
        const std::string text = record.substr(record.rfind('\t') + 1);
        EXPECT_NE(last.find(text), std::string::npos) << text;
    }
    std::vector<std::size_t> positions;
    for (std::size_t k = 0; k < 5; ++k) {
        const std::string& record = journal.records()[journal.records().size() - 5 + k];
        positions.push_back(last.find(record.substr(record.rfind('\t') + 1)));
    }
    EXPECT_TRUE(std::ranges::is_sorted(positions));
}

TEST(Load, CommandsThroughThePool) {
    chat::Server server(shards(16), chat::ChatStore(capacity));
    chat::Session alice = server.login("alice");
    ASSERT_TRUE(server.handle(alice, "/join #pool").ok);
    chat::ThreadPool pool(threads);
    std::vector<std::future<chat::Response>> answers;
    answers.reserve(10000);
    for (int i = 0; i < 10000; ++i) {
        // Сессия — одна на всех: handle меняет в ней только кэш пользователя,
        // а он уже заполнен входом. Своя сессия на поток — этап 15.
        answers.push_back(pool.submit([&server, &alice, i] { return server.handle(alice, std::format("/msg #pool {}", i)); }));
    }
    for (auto& answer : answers) {
        EXPECT_TRUE(answer.get().ok);
    }
    EXPECT_EQ(server.chat().history_size("#pool"), 10001u);
}
