#include "kvs/commands.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <format>
#include <limits>
#include <memory>
#include <optional>
#include <ranges>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "kvs/call.hpp"
#include "kvs/errors.hpp"
#include "kvs/ivalue.hpp"
#include "kvs/lexer.hpp"
#include "kvs/reply.hpp"
#include "kvs/value.hpp"

namespace kvs {
namespace {

// Этап 9: формат ответа — дело Reply (reply.hpp, Pure Fabrication).
[[nodiscard]] Response ok(std::string text) {
    return Reply::ok(std::move(text));
}

// Сложение с проверкой переполнения. Необходимость нашёл фаззер этапа 3:
// переполнение знакового целого — неопределённое поведение.
[[nodiscard]] std::int64_t checked_add(std::string_view key, std::int64_t current, std::int64_t by) {
    constexpr std::int64_t max = std::numeric_limits<std::int64_t>::max();
    constexpr std::int64_t min = std::numeric_limits<std::int64_t>::min();
    if ((by > 0 && current > max - by) || (by < 0 && current < min - by)) {
        throw OverflowError(std::string(key), current, by);
    }
    return current + by;
}

// Значение ключа или исключение — одна точка, где отсутствие ключа
// превращается в ошибку. Этап 7: ссылка, а не копия (Store::lookup) — до
// этапа 7 каждый GET копировал значение целиком.
[[nodiscard]] const Value& require(const Store& store, std::string_view key) {
    const auto value = store.lookup(key);
    if (!value) {
        throw KeyNotFoundError(std::string(key));
    }
    return value->get();
}

// Строка ключа или TypeMismatchError. Отсутствующий ключ — пустое значение.
[[nodiscard]] std::string text_of(const Store& store, std::string_view key) {
    const auto value = store.lookup(key);
    if (!value) {
        return {};
    }
    const auto* const text = value->get().as<StringValue>();
    if (text == nullptr) {
        throw TypeMismatchError(std::string(key), "string", std::string(value->get().type_name()));
    }
    return text->data();
}

// --- Обработчики. Первый параметр — хранилище, остальные — аргументы
// команды; реестр разбирает их по типам параметров сам. -------------------
//
// Этап 11: обработчик команды с одним ключом получает шард этого ключа —
// обычное хранилище прошлых этапов, — и весь обработчик выполняется под
// замком шарда (keyed, ниже). Поэтому INCR — чтение и запись — атомарен:
// между lookup и set другой поток в этот шард не войдёт. Без замка на всю
// команду два INCR из двух потоков прочитали бы одно значение и записали
// одно и то же — потерянное обновление.

// Этап 12: предел длины значения — из конфигурации, которую меняет CONFIG
// SET. Конфигурация читается один раз на команду: в ответе и в проверке —
// одна и та же версия.
Response set_value(Call& call, std::string_view key, std::string_view value) {
    const std::size_t limit = call.config().max_value;
    if (limit != 0 && value.size() > limit) {
        throw KvError(std::format("value is {} bytes, max-value is {}", value.size(), limit));
    }
    return call.on_key(key, [&](Store& store) {
        store.set(std::string(key), Value(value));
        return ok("OK");
    });
}

// Этап 12: попадание и промах — в метрики STATS.
Response get_value(Call& call, std::string_view key) {
    Metrics* const metrics = call.runtime() != nullptr ? &call.runtime()->metrics : nullptr;
    try {
        Response response = call.on_key(key, [&](Store& store) { return ok(require(store, key).to_string()); });
        if (metrics != nullptr) {
            metrics->on_hit();
        }
        return response;
    } catch (const KeyNotFoundError&) {
        if (metrics != nullptr) {
            metrics->on_miss();
        }
        throw;
    }
}

Response delete_key(Store& store, std::string_view key) {
    if (!store.del(key)) {
        throw KeyNotFoundError(std::string(key));
    }
    return ok("OK");
}

// EXISTS key [key ...]: сколько из названных ключей есть в хранилище, как в
// Redis. Этап 8: подсчёт — count_if, а не цикл со счётчиком. Повтор ключа
// считается повторно — тоже как в Redis.
//
// Этап 11: ключи в разных шардах, и каждый проверяется под своим замком по
// очереди. Ответ — не снимок: между проверками ключ мог появиться или
// исчезнуть. Тот же ответ дал бы Redis Cluster.
Response exists(Call& call, std::string_view first, Rest more) {
    const auto present = [&call](std::string_view key) { return call.store().contains(key); };
    const auto count = (present(first) ? 1 : 0) + std::ranges::count_if(more.tokens, present);
    return ok(std::to_string(count));
}

Response type_of(Store& store, std::string_view key) {
    return ok(std::string(require(store, key).type_name()));
}

// INCR key [step]: необязательный аргумент — std::optional, и арность «1 или
// 2» реестр выводит из сигнатуры сам.
Response increment(Store& store, std::string_view key, std::optional<std::int64_t> step) {
    const std::int64_t by = step.value_or(1);
    const auto current = store.lookup(key);
    if (!current) {
        store.set(std::string(key), Value(by));
        return ok(std::format("{}", by));
    }
    const IntValue* const number = current->get().as<IntValue>();
    if (number == nullptr) {
        throw TypeMismatchError(std::string(key), "int", std::string(current->get().type_name()));
    }
    const std::int64_t next = checked_add(key, number->data(), by);
    store.set(std::string(key), Value(next));
    return ok(std::format("{}", next));
}

// MSET k1 v1 k2 v2 ...: пар сколько угодно, поэтому Rest. Чётность — правило
// команды, а не формы аргументов, и проверяется здесь.
//
// Этап 11: ключи в разных шардах. Все их шарды захватываются разом — в
// порядке номеров (BasicShardedStore::with_keys, тесты Deadlock.*). Сильная
// гарантия прежняя, но копируется уже не всё хранилище, а только задетые
// шарды: каждый получает свои пары на копии, и лишь когда все копии
// построены, они меняются местами с оригиналами — обменом, который не
// бросает. Предел объёма шарда отверг пару — не изменился ни один шард.
Response set_many(Call& call, Rest tokens) {
    if (tokens.tokens.size() % 2 != 0) {
        throw ParseError("MSET expects key-value pairs", std::string(tokens.tokens.back()));
    }
    std::vector<std::pair<std::string, Value>> pairs;
    pairs.reserve(tokens.tokens.size() / 2);
    // Этап 8: views::chunk(2) из C++23 режет токены на пары — вместо
    // индекса с шагом 2.
    for (const auto pair : tokens.tokens | std::views::chunk(2)) {
        // Этап 7: emplace_back из двух string_view, а не из временных
        // std::string и Value. С временными пара строилась бы из них
        // перемещением — ещё два объекта и два перемещения на каждую пару;
        // так строка и значение рождаются прямо в элементе вектора
        // (tests/test_emplace.cpp показывает разницу на Traced).
        pairs.emplace_back(pair[0], pair[1]);
    }
    std::vector<std::string_view> keys;
    keys.reserve(pairs.size());
    for (const auto& [key, value] : pairs) {
        keys.push_back(key);
    }
    return call.on_keys(keys, [&](ShardedStore::Locked& locked) {
        // Копия каждого задетого шарда — на копии все его пары, в исходном
        // порядке: MSET a 1 a 2 оставляет 2.
        std::vector<Store> next;
        next.reserve(locked.indices().size());
        for (const std::size_t index : locked.indices()) {
            next.push_back(locked.shard(index));
        }
        for (const auto& [key, value] : pairs) {
            const auto position = std::ranges::lower_bound(locked.indices(), call.store().shard_of(key));
            next[static_cast<std::size_t>(position - locked.indices().begin())].set(key, value);
        }
        // Точка невозврата: дальше только обмены, а они noexcept.
        for (std::size_t i = 0; i < next.size(); ++i) {
            swap(locked.shard(locked.indices()[i]), next[i]);
        }
        return ok("OK");
    });
}

// --- Этап 7: списки ------------------------------------------------------
//
// Список меняется на месте, через Store::modify: до этапа 7 RPUSH копировал
// весь список ради одного элемента. Ключа нет — новый список записывается
// через set одной операцией: создать пустой и потом дописать — две записи, и
// если вторая упрётся в предел памяти, останется пустой список.

[[nodiscard]] ListValue& as_list(std::string_view key, Value& value) {
    ListValue* const items = value.as<ListValue>();
    if (items == nullptr) {
        throw TypeMismatchError(std::string(key), "list", std::string(value.type_name()));
    }
    return *items;
}

[[nodiscard]] const ListValue& as_list(std::string_view key, const Value& value) {
    const ListValue* const items = value.as<ListValue>();
    if (items == nullptr) {
        throw TypeMismatchError(std::string(key), "list", std::string(value.type_name()));
    }
    return *items;
}

enum class End { Front, Back };

Response push(Store& store, std::string_view key, std::string_view item, End end) {
    if (!store.contains(key)) {
        auto created = std::make_unique<ListValue>();
        created->push_back(std::string(item));
        store.set(std::string(key), Value(std::move(created)));
        return ok("1");
    }
    const std::size_t length = store.modify(key, item.size(), [&](Value& value) {
        ListValue& items = as_list(key, value);
        if (end == End::Front) {
            items.push_front(std::string(item));
        } else {
            items.push_back(std::string(item));
        }
        return items.length();
    });
    return ok(std::format("{}", length));
}

// Снятие последнего элемента удаляет ключ, как в Redis: пустых списков в
// хранилище не бывает, и TYPE пустого списка не нужно придумывать.
Response pop(Store& store, std::string_view key, End end) {
    if (!store.contains(key)) {
        return ok(std::string(Reply::nil));
    }
    auto [item, now_empty] = store.modify(key, 0, [&](Value& value) {
        ListValue& items = as_list(key, value);
        std::string taken = end == End::Front ? items.pop_front() : items.pop_back();
        return std::pair{std::move(taken), items.empty()};
    });
    if (now_empty) {
        static_cast<void>(store.del(key));
    }
    return ok(std::move(item));
}

Response push_front(Store& store, std::string_view key, std::string_view item) {
    return push(store, key, item, End::Front);
}

Response push_back(Store& store, std::string_view key, std::string_view item) {
    return push(store, key, item, End::Back);
}

Response pop_front(Store& store, std::string_view key) {
    return pop(store, key, End::Front);
}

Response pop_back(Store& store, std::string_view key) {
    return pop(store, key, End::Back);
}

Response list_length(Store& store, std::string_view key) {
    return ok(std::format("{}", as_list(key, require(store, key)).length()));
}

// LRANGE key start stop: индексы как у Redis — отрицательные от конца,
// LRANGE key 0 -1 — весь список.
Response list_range(Store& store, std::string_view key, std::int64_t start, std::int64_t stop) {
    const auto value = store.lookup(key);
    if (!value) {
        return ok(std::string(Reply::empty_list));
    }
    return Reply::lines(as_list(key, value->get()).range(start, stop));
}

// Этап 11: KEYS, SCAN, KEYSRANGE и MEMORY обходят шарды по одному
// (for_each_shard): ответ собирается из шардов, каждый из которых был
// захвачен ненадолго. Снимком всего хранилища он не является.
Response list_keys(Call& call, std::optional<std::string_view> pattern, std::optional<std::size_t> limit) {
    const std::size_t wanted = limit.value_or(call.config().keys_limit);   // этап 12: из CONFIG
    std::vector<std::string> found;
    call.store().for_each_shard([&](std::size_t, const Store& shard) {
        if (found.size() < wanted) {
            std::vector<std::string> part = shard.keys(pattern.value_or("*"), wanted - found.size());
            std::ranges::move(part, std::back_inserter(found));
        }
    });
    return Reply::lines(found);
}

// --- Этап 8: SCAN и KEYSRANGE --------------------------------------------

// SCAN cursor [pattern] [count]: первая строка ответа — курсор следующей
// страницы, 0 — конец обхода; дальше — ключи страницы. count — сколько
// корзин посмотреть за вызов, по умолчанию 10.
//
// Этап 11: курсор помнит и шард, и позицию в нём: курсор = позиция · N +
// номер шарда. Шард дочитан (его курсор вернулся в 0) — следующий вызов
// начинает следующий шард; дочитан последний — курсор 0, обход окончен.
// При одном шарде курсор совпадает с прежним.
Response scan_keys(Call& call, std::size_t cursor, std::optional<std::string_view> pattern,
                   std::optional<std::size_t> count) {
    const std::size_t shards = call.store().shard_count();
    const std::size_t shard = cursor % shards;
    const auto page = call.shards().with_shard(shard, [&](const Store& store) {
        return store.scan_page(cursor / shards, count.value_or(10), pattern.value_or("*"));
    });
    const std::size_t next = page.next_cursor != 0  ? page.next_cursor * shards + shard
                             : shard + 1 < shards ? shard + 1
                                                  : 0;
    // Курсор — первой строкой, ключи — следующими: курсор впереди всего
    // диапазона, и склейка — Reply::lines.
    const std::string cursor_line = std::format("{}", next);
    std::vector<std::string_view> lines{cursor_line};
    lines.insert(lines.end(), page.keys.begin(), page.keys.end());
    return Reply::lines(lines);
}

// KEYSRANGE from to [limit]: ключи от from до to включительно в порядке
// строк — по упорядоченному индексу.
//
// Этап 11: у каждого шарда свой упорядоченный индекс. Каждый отдаёт до
// limit первых ключей диапазона, и общий ответ — их слияние с тем же
// пределом: первые limit ключей всего хранилища заведомо среди них.
Response keys_range(Call& call, std::string_view from, std::string_view to, std::optional<std::size_t> limit) {
    const std::size_t wanted = limit.value_or(default_keys_limit);
    std::vector<std::string> merged;
    call.store().for_each_shard([&](std::size_t, const Store& shard) {
        std::vector<std::string> part = shard.keys_range(from, to, wanted);
        std::vector<std::string> both;
        both.reserve(merged.size() + part.size());
        std::ranges::merge(std::move(merged), std::move(part), std::back_inserter(both));
        if (both.size() > wanted) {
            both.resize(wanted);
        }
        merged = std::move(both);
    });
    return Reply::lines(merged);
}

Response version_of(Store& store, std::string_view key) {
    const auto version = store.version(key);
    if (!version) {
        throw KeyNotFoundError(std::string(key));
    }
    return ok(std::format("generation={} timestamp={} author={}", version->generation,
                          version->timestamp, version->author));
}

// --- Домашнее задание этапа 6: три команды, по одной строке регистрации. --

// APPEND key value: дописать к строке, вернуть новую длину. Нет ключа —
// создаётся, как в Redis.
Response append(Store& store, std::string_view key, std::string_view suffix) {
    std::string text = text_of(store, key);
    text += suffix;
    const std::size_t length = text.size();
    store.set(std::string(key), Value(std::move(text)));
    return ok(std::format("{}", length));
}

// STRLEN key: длина строки; нет ключа — 0.
Response string_length(Store& store, std::string_view key) {
    return ok(std::format("{}", text_of(store, key).size()));
}

// GETSET key value: вернуть старое значение и записать новое. Это одна
// операция хранилища — exchange, — а не get и затем set: на этапе 11, когда
// хранилище станет общим для потоков, пара get + set была бы гонкой — между
// ними другой поток успел бы записать своё, и его значение потерялось бы.
Response get_and_set(Store& store, std::string_view key, std::string_view value) {
    const std::optional<Value> old = store.exchange(std::string(key), Value(value));
    return ok(old ? old->to_string() : std::string(Reply::nil));
}

// --- Этап 9 ---------------------------------------------------------------

// MEMORY: занятый объём и предел. До этапа 9 эту команду обрабатывал
// консольный клиент сам, мимо реестра, дотягиваясь до хранилища через
// сервер (закон Деметры, docs/audit.md, запись 8): по сети её не было бы
// вовсе. Текст ответа прежний.
//
// Этап 11: сумма по шардам; предел — сумма пределов шардов.
Response memory(Call& call) {
    const auto limit = call.store().memory_limit();
    return ok(std::format("used {} bytes, limit {}", call.store().used_bytes(),
                          limit ? std::format("{} bytes", *limit) : std::string("none")));
}

// IDLETIME key: секунд с последней записи ключа, как OBJECT IDLETIME у
// Redis. Время — от часов хранилища (IClock): тест сдвигает подставные часы
// и получает ответ мгновенно.
Response idle_time(Store& store, std::string_view key) {
    const auto idle = store.idle_time(key);
    if (!idle) {
        throw KeyNotFoundError(std::string(key));
    }
    return ok(std::format("{}", std::chrono::duration_cast<std::chrono::seconds>(*idle).count()));
}

// --- Этап 11 ---------------------------------------------------------------

// EXPIRE key seconds: срок жизни ключа. 1 — срок поставлен, 0 — ключа нет,
// как у Redis. Ключ удалит сборщик (Server::sweep), не позже чем через период
// сборщика после срока.
Response expire(Store& store, std::string_view key, std::int64_t seconds) {
    return ok(store.expire(key, std::chrono::seconds(seconds)) ? "1" : "0");
}

// TTL key: секунд до истечения; -1 — срока нет, -2 — ключа нет, как у Redis.
Response time_to_live(Store& store, std::string_view key) {
    if (!store.contains(key)) {
        return ok("-2");
    }
    const auto left = store.ttl(key);
    return ok(left ? std::format("{}", std::chrono::ceil<std::chrono::seconds>(*left).count()) : "-1");
}

// COMPACT: внеочередная сборка просроченных ключей во всех шардах. Ответ —
// сразу, работа — в фоне (Server::start_compaction, std::promise); результат —
// командой COMPACTION. Если сборка уже идёт, вторая не запускается.
Response compact(Call& call) {
    if (call.admin() == nullptr) {
        throw KvError("COMPACT is not available here");
    }
    return ok(call.admin()->start_compaction() ? "compaction started" : "compaction already running");
}

Response compaction(Call& call) {
    if (call.admin() == nullptr) {
        throw KvError("COMPACTION is not available here");
    }
    return ok(call.admin()->compaction_status());
}

// --- Этап 12 ----------------------------------------------------------------

// STATS: счётчики метрик. Без сервера (восстановление, execute) их нет.
Response stats(Call& call) {
    if (call.runtime() == nullptr) {
        throw KvError("STATS is not available here");
    }
    return ok(call.runtime()->metrics.to_string());
}

// CONFIG GET — текущая конфигурация; CONFIG SET name value — новая версия.
// Новая версия строится целиком и публикуется одной записью указателя
// (Published::update): поток, читающий конфигурацию в это же время, видит
// либо прежнюю, либо новую, но не смесь.
Response config(Call& call, std::string_view action, std::optional<std::string_view> name,
                std::optional<std::string_view> value) {
    if (call.runtime() == nullptr) {
        throw KvError("CONFIG is not available here");
    }
    if (action == "GET" && !name) {
        return ok(call.runtime()->config.get().to_string());
    }
    if (action == "SET" && name && value) {
        std::optional<std::string> problem;
        call.runtime()->config.update([&](RuntimeConfig& next) {
            problem = set_field(next, *name, *value);
            return !problem;
        });
        if (problem) {
            throw KvError(*problem);
        }
        return ok("OK");
    }
    throw KvError("usage: CONFIG GET | CONFIG SET <name> <value>");
}

// Обработчик команды с одним ключом — под замком шарда этого ключа.
// Ключ — первый аргумент команды; остальные передаются как есть. Сигнатура
// обёртки выводится из сигнатуры обработчика, и реестр по ней по-прежнему
// сам выводит арность и типы аргументов.
template <class... Args>
[[nodiscard]] auto keyed(Response (*handler)(Store&, std::string_view, Args...)) {
    return [handler](Call& call, std::string_view key, Args... args) {
        return call.on_key(key, [&](Store& shard) { return handler(shard, key, args...); });
    };
}

}  // namespace

const CommandRegistry<Call>& commands() {
    // Реестр строится один раз, при первом обращении; инициализация
    // локальной статической переменной потокобезопасна по стандарту.
    static const CommandRegistry<Call> registry = [] {
        CommandRegistry<Call> table;
        table.add("SET", Effect::Writes, set_value)
            .add("GET", Effect::Reads, get_value)
            .add("DEL", Effect::Writes, keyed(delete_key))
            .add("EXISTS", Effect::Reads, exists)
            .add("TYPE", Effect::Reads, keyed(type_of))
            .add("INCR", Effect::Writes, keyed(increment))
            .add("MSET", Effect::Writes, set_many)
            .add("LPUSH", Effect::Writes, keyed(push_front))
            .add("RPUSH", Effect::Writes, keyed(push_back))
            .add("LPOP", Effect::Writes, keyed(pop_front))
            .add("RPOP", Effect::Writes, keyed(pop_back))
            .add("LRANGE", Effect::Reads, keyed(list_range))
            .add("LLEN", Effect::Reads, keyed(list_length))
            .add("KEYS", Effect::Reads, list_keys)
            .add("SCAN", Effect::Reads, scan_keys)
            .add("KEYSRANGE", Effect::Reads, keys_range)
            .add("VERSION", Effect::Reads, keyed(version_of))
            .add("APPEND", Effect::Writes, keyed(append))
            .add("STRLEN", Effect::Reads, keyed(string_length))
            .add("GETSET", Effect::Writes, keyed(get_and_set))
            .add("MEMORY", Effect::Reads, memory)
            .add("IDLETIME", Effect::Reads, keyed(idle_time))
            .add("EXPIRE", Effect::Writes, keyed(expire))
            .add("TTL", Effect::Reads, keyed(time_to_live))
            // COMPACT в журнал не пишется: удалённые сборкой ключи сборка
            // пишет сама, как DEL, — по одному под замком своего шарда.
            .add("COMPACT", Effect::Reads, compact)
            .add("COMPACTION", Effect::Reads, compaction)
            // Этап 12.
            .add("STATS", Effect::Reads, stats)
            .add("CONFIG", Effect::Reads, config);
        return table;
    }();
    return registry;
}

// Однопоточный путь прошлых этапов — для тестов, которые работают с одним
// хранилищем: на время команды оно становится единственным шардом и
// возвращается на место, даже если команда бросила. Перемещение хранилища
// не бросает, поэтому и возврат надёжен.
Response execute(Store& store, std::string_view line) {
    ShardedStore one(std::move(store));
    struct GiveBack {
        ShardedStore& from;
        Store& to;
        ~GiveBack() {
            from.with_shard(0, [this](Store& shard) { to = std::move(shard); });
        }
    } const give_back{one, store};
    return execute(one, line);
}

Response execute(ShardedStore& store, std::string_view line) {
    const Tokens tokens = tokenize(line);
    const auto bound = commands().bind(tokens, line);
    Call call(store, line, bound.writes());
    return bound(call);
}

}  // namespace kvs
