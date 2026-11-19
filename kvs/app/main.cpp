#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <exception>
#include <iostream>
#include <memory>
#include <optional>
#include <print>
#include <string>
#include <string_view>
#include <utility>

#include "kvs/compose.hpp"
#include "kvs/thread_pool.hpp"

namespace {

// Этап 5: стандарт C++23, вывод через std::print. Этап 6: команды
// APPEND, STRLEN и GETSET — каждая добавлена одной строкой в реестр. Текст справки — одна
// сырая строка: так её видно целиком, как она будет напечатана.
void print_help() {
    std::print(R"(Commands:
  SET <key> <value>          store a value (quote values with spaces)
  MSET <k1> <v1> <k2> <v2>   store several, all or nothing
  GET <key>                  read a value
  DEL <key>                  delete a key
  EXISTS <key> [key...]      how many of the keys exist
  TYPE <key>                 type of the value
  INCR <key> [step]          increment an integer
  LPUSH <key> <item>         prepend to a list
  RPUSH <key> <item>         append to a list
  LPOP <key> / RPOP <key>    take from the head / the tail
  LRANGE <key> <from> <to>   items by index, negative from the end: 0 -1 is all
  LLEN <key>                 length of a list
  KEYS [pattern] [limit]     list keys matching a glob, * and ?
  SCAN <cursor> [pattern] [count]   one page of keys; repeat until cursor is 0
  KEYSRANGE <from> <to> [limit]     keys between from and to, in order
  VERSION <key>              generation and timestamp of the record
  APPEND <key> <suffix>      append to a string, returns the new length
  STRLEN <key>               length of a string, 0 if absent
  GETSET <key> <value>       store a value, return the previous one
  IDLETIME <key>             seconds since the key was last written
  MEMORY                     used bytes and the limit
  EXPIRE <key> <seconds>     remove the key when the time runs out
  TTL <key>                  seconds left; -1 no expiry, -2 no key
  COMPACT                    remove expired keys now, in the background
  COMPACTION                 state of the last COMPACT
  STATS                      operations, GET hits and misses, keys expired by TTL
  CONFIG GET                 current settings
  CONFIG SET <name> <value>  max-value, keys-limit or sweep-ms
  DEMO                       capture by reference vs by value
  HELP / QUIT
)");
}

void print_usage() {
    std::println(stderr, "usage: kvs_cli [--maxmemory=BYTES] [--log=PATH] [--engine=std|hash|bad-hash|open]\n"
                         "               [--events] [--brokers=HOST:PORT] [--topic=NAME]\n"
                         "               [--shards=N] [--threads=N] [--sweep-ms=MS|--no-sweep]");
}

// Этап 11: хранилище — шарды, и обход идёт по каждому под его замком.
void run_capture_demo(const kvs::ShardedStore& shards) {
    int by_reference = 0;
    int by_value = 0;
    shards.for_each_shard([&](std::size_t, const kvs::Store& store) {
        store.for_each([&by_reference](const std::string&, const kvs::Value& value) {
            by_reference += static_cast<int>(value.size());
        });
        store.for_each([by_value](const std::string&, const kvs::Value& value) mutable {
            by_value += static_cast<int>(value.size());
        });
    });

    std::println("captured by reference: {}", by_reference);
    std::println("captured by value:     {}   (the lambda changed its own copy)", by_value);
}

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
kvs::KafkaOptions& events_of(kvs::Config& options) {
    if (!options.events) {
        options.events.emplace();
    }
    return *options.events;
}

// Этап 11: параметры запуска — конфигурация сервера и размер пула, который
// исполняет команды. Пул — дело консольного клиента, а не сервера: на этапе
// 15 команды будут исполнять сетевые сессии.
struct Arguments {
    kvs::Config config;
    std::size_t threads = kvs::ThreadPool::default_size();
};

// Разбор аргументов. Неизвестный аргумент — отказ запуска, а не молчаливое
// игнорирование: опечатка в «--maxmemroy» иначе дала бы хранилище без
// предела, и заметил бы это только тот, у кого кончилась память.
// Этап 9: движок по умолчанию — из KVS_ENGINE, как и у тестов; окружение
// читает консольный клиент, а не ядро.
[[nodiscard]] std::optional<Arguments> parse_arguments(int argc, char* argv[]) {
    constexpr std::string_view memory_prefix = "--maxmemory=";
    constexpr std::string_view log_prefix = "--log=";
    constexpr std::string_view engine_prefix = "--engine=";
    constexpr std::string_view brokers_prefix = "--brokers=";
    constexpr std::string_view topic_prefix = "--topic=";
    constexpr std::string_view shards_prefix = "--shards=";
    constexpr std::string_view threads_prefix = "--threads=";
    constexpr std::string_view sweep_prefix = "--sweep-ms=";
    Arguments arguments;
    kvs::Config& options = arguments.config;
    options.engine = kvs::default_engine_kind();
    for (int i = 1; i < argc; ++i) {
        const std::string_view argument = argv[i];
        if (argument.substr(0, memory_prefix.size()) == memory_prefix) {
            options.memory_limit = to_size(argument.substr(memory_prefix.size()));
            if (!options.memory_limit) {
                return std::nullopt;
            }
        } else if (argument.substr(0, log_prefix.size()) == log_prefix &&
                   argument.size() > log_prefix.size()) {
            options.log = std::string(argument.substr(log_prefix.size()));
        } else if (argument.starts_with(engine_prefix)) {
            // Этап 8: движок хранилища — параметр запуска.
            const auto engine = kvs::parse_engine_kind(argument.substr(engine_prefix.size()));
            if (!engine) {
                return std::nullopt;
            }
            options.engine = *engine;
        } else if (argument == "--events") {
            // Этап 10: публикация событий. --brokers и --topic включают её
            // сами: брокер указывают затем, чтобы в него писать.
            events_of(options);
        } else if (argument.starts_with(brokers_prefix) && argument.size() > brokers_prefix.size()) {
            events_of(options).brokers = std::string(argument.substr(brokers_prefix.size()));
        } else if (argument.starts_with(topic_prefix) && argument.size() > topic_prefix.size()) {
            events_of(options).topic = std::string(argument.substr(topic_prefix.size()));
        } else if (argument.starts_with(shards_prefix)) {
            const auto count = to_size(argument.substr(shards_prefix.size()));
            if (!count || *count == 0) {
                return std::nullopt;
            }
            options.shards = *count;
        } else if (argument.starts_with(threads_prefix)) {
            const auto count = to_size(argument.substr(threads_prefix.size()));
            if (!count || *count == 0) {
                return std::nullopt;
            }
            arguments.threads = *count;
        } else if (argument.starts_with(sweep_prefix)) {
            const auto ms = to_size(argument.substr(sweep_prefix.size()));
            if (!ms || *ms == 0) {
                return std::nullopt;
            }
            options.sweep = std::chrono::milliseconds(*ms);
        } else if (argument == "--no-sweep") {
            options.sweep.reset();
        } else {
            return std::nullopt;
        }
    }
    return arguments;
}

}  // namespace

int main(int argc, char* argv[]) {
    const auto arguments = parse_arguments(argc, argv);
    if (!arguments) {
        print_usage();
        return 2;
    }

    const kvs::Config* const options = &arguments->config;

    // Запуск — отдельная граница, не командная: журнал не открылся или не
    // воспроизвёлся, и работать дальше нельзя. Этап 11: сервер не
    // перемещается и приходит по unique_ptr.
    std::unique_ptr<kvs::Server> server;
    try {
        server = kvs::make_server(*options);
    } catch (const std::exception& e) {
        std::println(stderr, "cannot start: {}", e.what());
        return 1;
    }

    std::println("KVS, stage 12, engine {}, {} shards, {} threads", server->store().engine_name(),
                 server->store().shard_count(), arguments->threads);
    if (options->events) {
        std::println("events: {} on {}", options->events->topic, options->events->brokers);
    }
    print_help();

    // Пул — после сервера: разрушается первым и дорабатывает принятые
    // команды, пока сервер ещё жив.
    kvs::ThreadPool pool(arguments->threads);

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
            run_capture_demo(server->store());
            continue;
        }
        // Вся обработка ошибок команд — внутри handle. Здесь нет ни одного
        // try: консольный клиент просто печатает ответ, каким бы он ни был.
        //
        // Этап 11: команду исполняет поток пула. Консоль одна, и ответ
        // нужен до следующей строки, поэтому клиент сразу ждёт future; на
        // этапе 15 так же будут ждать сетевые сессии, каждая своего ответа,
        // и пул будет работать на всех разом.
        std::println("{}", pool.submit([&server, line = std::move(raw)]() mutable {
                               return server->handle(std::move(line));
                           }).get().text);
    }
    if (server->lost_events() > 0) {
        std::println(stderr, "events lost: {}", server->lost_events());
    }
    return 0;
}
