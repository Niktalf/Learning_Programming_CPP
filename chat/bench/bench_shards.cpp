// Этап 11: пропускная способность чата в зависимости от числа потоков.
//
//   ./build-release/chat_bench_shards
//
// Часть 1 — хранилище напрямую, без разбора команд: меряется синхронизация.
// Три устройства одного и того же чата:
//   - global: одно хранилище — и комнаты, и реестр под одним мьютексом
//     (так чат жил до этапа 11);
//   - shards: 16 шардов комнат, у каждого std::mutex, реестр отдельно —
//     так работает сервер;
//   - shared: те же 16 шардов с std::shared_mutex — звёздочка этапа.
// Два профиля нагрузки на 64 комнаты:
//   - history95: 95 % чтений последних 10 сообщений, 5 % отправок;
//   - posts: только отправки.
//
// Часть 2 — сервер целиком, команда за командой через Server::handle:
//   - /msg: каждый поток пишет в свою комнату — горячий путь идёт мимо
//     реестра, потому что сессия держит указатель на пользователя;
//   - /whois: каждая команда идёт в реестр ников — один мьютекс на всех,
//     и шарды комнат ему не помогают.
//
// Результаты и выводы — docs/benchmarks.md.

#include <chrono>
#include <cstddef>
#include <memory>
#include <mutex>
#include <print>
#include <random>
#include <shared_mutex>
#include <string>
#include <thread>
#include <vector>

#include "chat/compose.hpp"
#include "chat/sharded_chat.hpp"

namespace {

constexpr std::size_t room_count = 64;
constexpr std::size_t operations_per_thread = 200000;
constexpr std::size_t commands_per_thread = 100000;
constexpr std::size_t history_limit = 10;

const std::vector<std::string>& rooms() {
    static const std::vector<std::string> all = [] {
        std::vector<std::string> made;
        made.reserve(room_count);
        for (std::size_t i = 0; i < room_count; ++i) {
            made.push_back("#room" + std::to_string(i));
        }
        return made;
    }();
    return all;
}

// Чат с 64 комнатами и одним участником в каждой; в каждой комнате уже
// лежит history_limit сообщений, чтобы чтению было что читать.
template <class Mutex>
[[nodiscard]] std::unique_ptr<chat::BasicShardedChat<chat::MessagePtr, Mutex>> filled(std::size_t shards) {
    using Chat = chat::BasicShardedChat<chat::MessagePtr, Mutex>;
    std::unique_ptr<Chat> made;
    if (shards <= 1) {
        made = std::make_unique<Chat>(chat::ChatStore(chat::EngineKind::Std));
    } else {
        std::vector<chat::ChatStore> stores;
        for (std::size_t i = 0; i < shards; ++i) {
            stores.emplace_back(chat::EngineKind::Std);
        }
        made = std::make_unique<Chat>(std::move(stores), chat::ChatStore(chat::EngineKind::Std));
    }
    const auto user = made->with_registry([](chat::ChatStore& registry) { return registry.register_user("bench"); });
    for (const std::string& room : rooms()) {
        made->with_room(room, [&](chat::ChatStore& shard) {
            shard.join(room, user);
            for (std::size_t i = 0; i < history_limit; ++i) {
                shard.post(room, std::make_unique<chat::TextMessage>("bench", "warm-up message"));
            }
        });
    }
    return made;
}

// Миллионы операций в секунду при threads потоках. percent_reads — доля
// чтений истории в процентах.
template <class Mutex>
[[nodiscard]] double run(chat::BasicShardedChat<chat::MessagePtr, Mutex>& chat, unsigned threads,
                         int percent_reads) {
    const auto started = std::chrono::steady_clock::now();
    {
        std::vector<std::jthread> workers;
        for (unsigned t = 0; t < threads; ++t) {
            workers.emplace_back([&chat, t, percent_reads] {
                std::mt19937_64 random(20261119 + t);
                std::uniform_int_distribution<std::size_t> pick(0, room_count - 1);
                std::uniform_int_distribution<int> percent(0, 99);
                std::size_t seen = 0;
                for (std::size_t i = 0; i < operations_per_thread; ++i) {
                    const std::string& room = rooms()[pick(random)];
                    if (percent(random) < percent_reads) {
                        // Чтение и разбор ответа — под замком, как у /history
                        // (Entry — ссылка в историю шарда).
                        seen += chat.with_room_shared(room, [&](const chat::ChatStore& shard) {
                            std::size_t length = 0;
                            const auto entries = shard.history_where(
                                room, [](const chat::MessagePtr&) { return true; }, history_limit);
                            for (const auto& entry : *entries) {
                                length += entry.message.get()->to_string().size();
                            }
                            return length;
                        });
                    } else {
                        chat.with_room(room, [&](chat::ChatStore& shard) {
                            shard.post(room, std::make_unique<chat::TextMessage>("bench", "hello from a thread"));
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

constexpr unsigned thread_counts[] = {1U, 2U, 4U, 8U};

template <class Mutex>
void row(const char* name, std::size_t shards, int percent_reads) {
    std::print("| {:<7} | {:<9} |", name, percent_reads == 0 ? "posts" : "history95");
    for (const unsigned threads : thread_counts) {
        // Свежий чат на каждый замер: истории не растут от замера к замеру.
        const auto chat = filled<Mutex>(shards);
        std::print(" {:>6.2f} |", run(*chat, threads, percent_reads));
    }
    std::println("");
}

// Часть 2: тысячи команд в секунду через сервер. Каждый поток — своя
// сессия и своя комната; command — что слать (to_line строит строку).
template <class Line>
[[nodiscard]] double serve(std::size_t shards, unsigned threads, Line to_line) {
    chat::Config config;
    config.shards = shards;
    const std::unique_ptr<chat::Server> server = chat::make_server(config);
    std::vector<chat::Session> sessions;
    sessions.reserve(threads);
    for (unsigned t = 0; t < threads; ++t) {
        sessions.push_back(server->login("user" + std::to_string(t)));
        static_cast<void>(server->handle(sessions.back(), "/join #own" + std::to_string(t)));
    }
    const auto started = std::chrono::steady_clock::now();
    {
        std::vector<std::jthread> workers;
        for (unsigned t = 0; t < threads; ++t) {
            workers.emplace_back([&, t] {
                const std::string line = to_line(t);
                for (std::size_t i = 0; i < commands_per_thread; ++i) {
                    static_cast<void>(server->handle(sessions[t], line));
                }
            });
        }
    }
    const std::chrono::duration<double> spent = std::chrono::steady_clock::now() - started;
    return static_cast<double>(commands_per_thread) * threads / spent.count() / 1e3;
}

template <class Line>
void server_row(const char* name, const char* command, std::size_t shards, Line to_line) {
    std::print("| {:<7} | {:<9} |", name, command);
    for (const unsigned threads : thread_counts) {
        std::print(" {:>6.0f} |", serve(shards, threads, to_line));
    }
    std::println("");
}

}  // namespace

int main() {
    std::println("hardware threads: {}", std::thread::hardware_concurrency());
    std::println("part 1: Mops/s, {} operations per thread, {} rooms", operations_per_thread, room_count);
    std::println("| chat    | profile   | 1      | 2      | 4      | 8      |");
    std::println("|---------|-----------|--------|--------|--------|--------|");
    for (const int profile : {95, 0}) {
        row<std::mutex>("global", 1, profile);
        row<std::mutex>("shards", 16, profile);
        row<std::shared_mutex>("shared", 16, profile);
    }

    std::println("");
    std::println("part 2: thousands of commands/s through Server::handle, {} per thread", commands_per_thread);
    std::println("| server  | command   | 1      | 2      | 4      | 8      |");
    std::println("|---------|-----------|--------|--------|--------|--------|");
    const auto post = [](unsigned t) { return "/msg #own" + std::to_string(t) + " hello"; };
    const auto whois = [](unsigned t) { return "/whois user" + std::to_string(t); };
    server_row("global", "/msg", 1, post);
    server_row("shards", "/msg", 16, post);
    server_row("global", "/whois", 1, whois);
    server_row("shards", "/whois", 16, whois);
}
