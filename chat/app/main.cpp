#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <iostream>
#include <memory>
#include <optional>
#include <print>
#include <string>
#include <string_view>
#include <utility>

#include "chat/compose.hpp"
#include "chat/thread_pool.hpp"
#include "chat/validate.hpp"

namespace {

// Этап 5: стандарт C++23, вывод через std::print. Этап 6: /kick и
// /rooms — каждая добавлена одной строкой в реестр; этап 8 — /since и /until. Текст справки — одна
// сырая строка: так её видно целиком, как она будет напечатана.
void print_help() {
    std::print(R"(Commands:
  /join <#room>                     join a room (creates it if needed)
  /leave <#room>                    leave a room
  /msg <#room>[,#room...] <text>    post to one or several rooms, all or none;
                                    :name: posts a reaction
  /who <#room>                      list room members
  /history <#room> [limit] [nick]   show the last messages, optionally of one author
  /type <#room> <index>             kind of a message
  /react <#room> <index> [n]        add to a reaction counter
  /topic <#room> ["topic"]          show or set the topic
  /nick <nickname>                  change your nickname
  /kick <#room> <nick>              remove a member from a room
  /rooms [#after] [count]           rooms in alphabetical order, one page at a time
  /since <#room> <ms> [limit]       first messages at or after a time (ms since epoch)
  /until <#room> <ms> [limit]       last messages at or before a time
  /whois <nick>                     how long a user has been idle
  /archive <#room>                  write the room history to a file, in the background
  /archived <#room>                 state of the last /archive of the room
  /inbox                            messages delivered to you since the last /inbox
  /stats                            delivered messages, connections, rooms, timed-out sessions
  /config [set <name> <value>]      max-message, idle-timeout or max-rooms
  DEMO                              capture by reference vs by value
  HELP / QUIT
)");
}

// Демонстрация этапа 1: один и тот же обход с двумя лямбдами. Этап 11: по
// каждому шарду под его замком.
void run_capture_demo(const chat::ShardedChat& chat) {
    int by_reference = 0;
    int by_value = 0;
    chat.for_each_shard([&](std::size_t, const chat::ChatStore& store) {
        store.for_each_room([&by_reference](const std::string&, const chat::History& history) {
            by_reference += static_cast<int>(history.size());
        });
        store.for_each_room([by_value](const std::string&, const chat::History& history) mutable {
            by_value += static_cast<int>(history.size());
        });
    });

    std::println("captured by reference: {}", by_reference);
    std::println("captured by value:     {}   (the lambda changed its own copy)", by_value);
}

struct Arguments {
    std::string nick = "guest";
    std::optional<std::string> log;
    chat::EngineKind engine = chat::default_engine_kind();
    std::optional<chat::KafkaOptions> events;   // этап 10
    std::size_t shards = 16;                    // этап 11
    std::size_t threads = chat::ThreadPool::default_size();
    std::optional<std::chrono::seconds> idle_timeout;
    std::optional<std::string> archive;
};

[[nodiscard]] std::optional<std::size_t> to_size(std::string_view digits) noexcept {
    std::size_t value = 0;
    const char* const last = digits.data() + digits.size();
    const auto [end, error] = std::from_chars(digits.data(), last, value);
    if (digits.empty() || error != std::errc{} || end != last) {
        return std::nullopt;
    }
    return value;
}

// Параметры событий: включить, если ещё не включены, и отдать для правки.
chat::KafkaOptions& events_of(Arguments& arguments) {
    if (!arguments.events) {
        arguments.events.emplace();
    }
    return *arguments.events;
}

// Разбор аргументов: необязательный ник, --log=PATH и --engine=NAME в любом
// порядке. Неизвестный ключ или движок — отказ запуска, а не молчаливое
// игнорирование.
[[nodiscard]] std::optional<Arguments> parse_arguments(int argc, char* argv[]) {
    constexpr std::string_view log_prefix = "--log=";
    constexpr std::string_view engine_prefix = "--engine=";
    constexpr std::string_view brokers_prefix = "--brokers=";
    constexpr std::string_view topic_prefix = "--topic=";
    constexpr std::string_view shards_prefix = "--shards=";
    constexpr std::string_view threads_prefix = "--threads=";
    constexpr std::string_view idle_prefix = "--idle-timeout=";
    constexpr std::string_view archive_prefix = "--archive=";
    Arguments arguments;
    bool nick_given = false;
    for (int i = 1; i < argc; ++i) {
        const std::string_view argument = argv[i];
        if (argument.starts_with(log_prefix) && argument.size() > log_prefix.size()) {
            arguments.log = std::string(argument.substr(log_prefix.size()));
        } else if (argument.starts_with(engine_prefix)) {
            const auto engine = chat::parse_engine_kind(argument.substr(engine_prefix.size()));
            if (!engine) {
                return std::nullopt;
            }
            arguments.engine = *engine;
        } else if (argument == "--events") {
            // Этап 10: публикация событий. --brokers и --topic включают её
            // сами: брокер указывают затем, чтобы в него писать.
            events_of(arguments);
        } else if (argument.starts_with(brokers_prefix) && argument.size() > brokers_prefix.size()) {
            events_of(arguments).brokers = std::string(argument.substr(brokers_prefix.size()));
        } else if (argument.starts_with(topic_prefix) && argument.size() > topic_prefix.size()) {
            events_of(arguments).topic = std::string(argument.substr(topic_prefix.size()));
        } else if (argument.starts_with(shards_prefix) || argument.starts_with(threads_prefix) ||
                   argument.starts_with(idle_prefix)) {
            // Этап 11: числа больше нуля.
            const std::size_t at = argument.find('=') + 1;
            const auto value = to_size(argument.substr(at));
            if (!value || *value == 0) {
                return std::nullopt;
            }
            if (argument.starts_with(shards_prefix)) {
                arguments.shards = *value;
            } else if (argument.starts_with(threads_prefix)) {
                arguments.threads = *value;
            } else {
                arguments.idle_timeout = std::chrono::seconds(*value);
            }
        } else if (argument.starts_with(archive_prefix) && argument.size() > archive_prefix.size()) {
            arguments.archive = std::string(argument.substr(archive_prefix.size()));
        } else if (!nick_given && argument.substr(0, 2) != "--") {
            arguments.nick = std::string(argument);
            nick_given = true;
        } else {
            return std::nullopt;
        }
    }
    return arguments;
}

}  // namespace

// Ник задаётся аргументом: chat_cli alice. Сменить его можно командой /nick.
int main(int argc, char* argv[]) {
    const auto arguments = parse_arguments(argc, argv);
    if (!arguments) {
        std::println(stderr, "usage: chat_cli [nickname] [--log=PATH] [--engine=std|hash|bad-hash|open]\n"
                             "                [--events] [--brokers=HOST:PORT] [--topic=NAME]\n"
                             "                [--shards=N] [--threads=N] [--idle-timeout=SECONDS] [--archive=DIR]");
        return 2;
    }
    // Ник из командной строки проверяется теми же правилами, что и /nick:
    // иначе ник из одних пробелов попал бы в реестр в обход разбора.
    if (const auto problem = chat::nick_problem(arguments->nick); problem) {
        std::println(stderr, "bad nickname: {}", *problem);
        return 2;
    }

    // Запуск — отдельная граница, не командная: журнал не открылся, и
    // работать дальше нельзя. Этап 11: сервер не перемещается и приходит по
    // unique_ptr.
    std::unique_ptr<chat::Server> server;
    try {
        chat::Config config;
        config.engine = arguments->engine;
        if (arguments->log) {
            config.log = *arguments->log;
        }
        config.events = arguments->events;
        config.shards = arguments->shards;
        config.idle_timeout = arguments->idle_timeout;
        if (arguments->archive) {
            config.archive = *arguments->archive;
        }
        server = chat::make_server(config);
    } catch (const std::exception& e) {
        std::println(stderr, "cannot start: {}", e.what());
        return 1;
    }
    // Реестр пуст, ник не может быть занят.
    chat::Session session = server->login(arguments->nick);

    std::println("CHAT, stage 12, engine {}, {} shards, {} threads, you are {}", server->chat().engine_name(),
                 server->chat().shard_count(), arguments->threads, session.nick);
    if (arguments->events) {
        std::println("events: {} on {}", arguments->events->topic, arguments->events->brokers);
    }
    print_help();

    // Пул — после сервера: разрушается первым и дорабатывает принятые
    // команды, пока сервер ещё жив.
    chat::ThreadPool pool(arguments->threads);

    std::string raw;   // объявлена до цикла: в неё читает std::getline
    while (std::getline(std::cin, raw)) {
        const std::string_view view = raw;
        if (view.find_first_not_of(' ') == std::string_view::npos) {
            continue;
        }
        if (view == "QUIT") {
            break;
        }
        if (view == "HELP") {
            print_help();
            continue;
        }
        if (view == "DEMO") {
            run_capture_demo(server->chat());
            continue;
        }
        // Вся обработка ошибок команд — внутри handle. Здесь нет ни одного
        // try: консольный клиент просто печатает ответ, каким бы он ни был.
        //
        // Этап 11: команду исполняет поток пула. Консоль одна, и ответ нужен
        // до следующей строки, поэтому клиент сразу ждёт future; на этапе 15
        // так же будут ждать сетевые сессии, каждая своего ответа.
        std::println("{}", pool.submit([&server, &session, line = std::move(raw)]() mutable {
                               return server->handle(session, std::move(line));
                           }).get().text);
    }
    server->logout(session);
    if (server->lost_events() > 0) {
        std::println(stderr, "events lost: {}", server->lost_events());
    }
    return 0;
}
