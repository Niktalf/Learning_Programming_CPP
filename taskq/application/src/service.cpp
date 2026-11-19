#include "taskq/service.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <charconv>
#include <cstdint>
#include <exception>
#include <format>
#include <future>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <ranges>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "taskq/errors.hpp"
#include "taskq/payload.hpp"

namespace taskq {
namespace {

constexpr std::string_view number_prefix = "num:";
constexpr std::string_view binary_prefix = "bin:";

[[nodiscard]] std::optional<std::int64_t> to_int(std::string_view text) noexcept {
    std::int64_t value = 0;
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (error != std::errc{} || end != text.data() + text.size()) {
        return std::nullopt;
    }
    return value;
}

[[nodiscard]] int hex_digit(char c) noexcept {
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }
    if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
    }
    return -1;
}

[[nodiscard]] std::optional<std::string> from_hex(std::string_view text) {
    if (text.size() % 2 != 0) {
        return std::nullopt;
    }
    std::string bytes;
    bytes.reserve(text.size() / 2);
    for (std::size_t i = 0; i < text.size(); i += 2) {
        const int high = hex_digit(text[i]);
        const int low = hex_digit(text[i + 1]);
        if (high < 0 || low < 0) {
            return std::nullopt;
        }
        bytes.push_back(static_cast<char>(high * 16 + low));
    }
    return bytes;
}

// Тело задачи по префиксу: num:42 — числовой аргумент, bin:cafe — двоичные
// данные в шестнадцатеричной записи, всё остальное — текстовая команда.
// Некорректный префиксный вид — ошибка разбора тела, а не тихий текст.
[[nodiscard]] PayloadPtr make_payload(std::string_view body) {
    if (body.substr(0, number_prefix.size()) == number_prefix) {
        const auto value = to_int(body.substr(number_prefix.size()));
        if (!value) {
            throw ParseError("num: payload must be a 64-bit integer", std::string(body));
        }
        return std::make_unique<NumericPayload>(*value);
    }
    if (body.substr(0, binary_prefix.size()) == binary_prefix) {
        auto bytes = from_hex(body.substr(binary_prefix.size()));
        if (!bytes) {
            throw ParseError("bin: payload must be an even number of hex digits",
                             std::string(body));
        }
        return std::make_unique<BinaryPayload>(std::move(*bytes));
    }
    return std::make_unique<TextPayload>(std::string(body));
}

// Сложение с проверкой переполнения. Необходимость нашёл фаззер из домашнего
// задания: переполнение знакового целого — неопределённое поведение.
[[nodiscard]] std::int64_t checked_add(TaskId id, std::int64_t current, std::int64_t by) {
    constexpr std::int64_t max = std::numeric_limits<std::int64_t>::max();
    constexpr std::int64_t min = std::numeric_limits<std::int64_t>::min();
    if ((by > 0 && current > max - by) || (by < 0 && current < min - by)) {
        throw OverflowError(id, current, by);
    }
    return current + by;
}

// Строка задачи для LIST и PEEK.
[[nodiscard]] std::string line_of(const Task& task) {
    return std::format("id={} prio={} {}", task.id(), task.priority(), task.to_string());
}

}  // namespace


namespace {

[[nodiscard]] std::vector<TaskStore> one(TaskStore store) {
    std::vector<TaskStore> stores;
    stores.push_back(std::move(store));
    return stores;
}

}  // namespace

// --- Устройство ------------------------------------------------------------

Service::Service(TaskStore store, const IClock& clock, std::unique_ptr<ILogSink> log, RetryPolicy retry,
                 std::unique_ptr<IEventPublisher> events)
    : Service(one(std::move(store)), clock, std::move(log), retry, std::move(events)) {}

Service::Service(std::vector<TaskStore> stores, const IClock& clock, std::unique_ptr<ILogSink> log,
                 RetryPolicy retry, std::unique_ptr<IEventPublisher> events, std::size_t stripes)
    : shards_([&] {
          std::vector<Shard> shards;
          shards.reserve(stores.size());
          for (TaskStore& store : stores) {
              shards.emplace_back(std::move(store));
          }
          return shards;
      }()),
      directory_(stripes),
      config_(RuntimeConfig{default_lease_timeout, 0, retry}),
      log_(std::move(log)),
      events_(std::move(events)),
      clock_(&clock) {}

Service::~Service() {
    // Сначала остановить потоки, которые ходят в шарды: сборщик и PURGE.
    // Потоки PURGE забираются под замком, а ждутся без него — им самим
    // нужен purge_mutex_, чтобы записать итог.
    reaper_ = std::jthread();
    std::map<std::string, std::jthread, std::less<>> purgers;
    {
        const std::lock_guard lock(purge_mutex_);
        purgers.swap(purgers_);
    }
    purgers.clear();
    // Этап 12: последним — поток издателя. Событий больше не ставит никто;
    // он отдаёт издателю всё, что осталось в очереди, и выходит.
    if (notifier_.joinable()) {
        notifier_.request_stop();
        ready_.release();
        notifier_.join();
    }
}

void Service::start_notifier() {
    if (!events_ || notifying_) {
        return;
    }
    notifying_ = true;
    notifier_ = std::jthread([this](std::stop_token stop) {
        while (true) {
            // Разрешение семафора — одно на поставленное событие и одно на
            // выход (деструктор). Событие кладут в очередь до release, так
            // что за разрешением события оно в очереди уже есть.
            ready_.acquire();
            if (std::optional<DomainEvent> event = notices_.pop()) {
                try {
                    events_->publish(*event);
                } catch (...) {
                    ++lost_events_;
                }
                // release: wait_published, увидевший новое значение, видит и
                // всё, что издатель сделал при публикации (запись в фальшивого
                // издателя в тестах).
                delivered_.fetch_add(1, std::memory_order_release);
                continue;
            }
            if (stop.stop_requested()) {
                return;   // разрешение на выход, и очередь пуста
            }
        }
    });
}

void Service::wait_published() const noexcept {
    // relaxed для pushed_: нам нужно только число, поставленное к этому
    // моменту; acquire для delivered_ — пара release выше.
    const std::uint64_t target = pushed_.load(std::memory_order_relaxed);
    while (delivered_.load(std::memory_order_acquire) < target) {
        std::this_thread::yield();
    }
}

std::string_view Service::engine_name() const {
    return shards_.with_shard_shared(0, [](const Shard& shard) { return shard.store.engine_name(); });
}

// Этап 12: генератор номеров — атомарный счётчик, fetch_add с relaxed.
//
// Здесь различаются два требования, и это главное.
//
// Уникальность. fetch_add — неделимая операция чтения-изменения-записи: два
// потока не получат один номер ни при каком порядке памяти, даже relaxed.
// Все изменения одной атомарной переменной образуют единый порядок
// модификации, и каждый fetch_add читает значение, записанное предыдущим в
// этом порядке. Это свойство самой переменной, порядок памяти на него не
// влияет (тест Ids.UniqueUnderEightThreads).
//
// Упорядоченность. Если бы где-то по номеру делался вывод о других данных —
// «задача 7 получила номер позже задачи 6, значит, данные задачи 6 уже
// видны», — relaxed был бы неверен: он не даёт отношения «синхронизируется
// с», и поток, получивший номер 7, вправе не видеть ни одной записи потока,
// получившего 6. Не помог бы и acq_rel: он синхронизировал бы получателей
// номеров между собой, но «данные задачи 6» записываются после получения
// номера, и упорядочить их счётчик не может вовсе.
//
// В сервисе такого вывода нет. Задача становится видимой другим потокам
// только через шард: постановка — под замком шарда, и номер записывается в
// индекс и в хранилище под ним же; всё упорядочивает мьютекс. Номера могут
// даже ложиться в очередь не по возрастанию: поток с номером 8 вправе
// поставить задачу раньше потока с номером 7, — и это ничего не нарушает,
// потому что порядок выдачи задаёт ключ очереди (приоритет и номер
// постановки шарда), а не номер задачи. Поэтому relaxed — осознанно.
//
// До этапа 12 счётчик был под мьютексом — под замком шарда, вторым замком.
// Теперь — одна атомарная операция, и постановки разных шардов не ждут друг
// друга на нём.
TaskId Service::reserve_ids(std::size_t count) noexcept {
    return next_id_.fetch_add(count, std::memory_order_relaxed);
}

template <class F>
Response Service::with_task(TaskId id, F&& fn) {
    for (;;) {
        const auto index = directory_.find(id);
        if (!index) {
            throw UnknownTaskError(id);
        }
        std::optional<Response> done = shards_.with_shard(*index, [&](Shard& shard) -> std::optional<Response> {
            if (!shard.states.contains(id)) {
                return std::nullopt;   // задача уехала в другой шард, пока мы ждали замка
            }
            return fn(shard);
        });
        if (done) {
            return std::move(*done);
        }
    }
}

template <class F>
Response Service::with_task(TaskId id, F&& fn) const {
    for (;;) {
        const auto index = directory_.find(id);
        if (!index) {
            throw UnknownTaskError(id);
        }
        std::optional<Response> done =
            shards_.with_shard_shared(*index, [&](const Shard& shard) -> std::optional<Response> {
                if (!shard.states.contains(id)) {
                    return std::nullopt;
                }
                return fn(shard);
            });
        if (done) {
            return std::move(*done);
        }
    }
}

// --- Постановка --------------------------------------------------------------

// Постановка одной задачи и пакета — один путь: SUBMIT — пакет из одной.
//
// Сильная гарантия на уровне сервиса складывается из шагов, и порядок
// существен:
//   1. без замков — разбор тел;
//   2. под замками всех затронутых шардов — проверка очередей, номера,
//      задачи, записи о состоянии новых задач и записи индекса «номер →
//      шард» (всё это может бросить, но шарды не трогает); дальше постановка в хранилище шарда за
//      шардом (сильная гарантия submit_batch в каждом), а если бросит
//      второй шард — откат первого через discard, который не бросает;
//   3. перенос подготовленных записей в Lifecycle шардов (merge узлов, не
//      бросает), журнал и события.
//
// Этап 11: тела разбираются до замков — ошибка разбора не держит шард. Номера
// занимаются под замками шардов, после проверки очередей: SUBMIT в
// несуществующую очередь номера не тратит, как и раньше. Счётчик — под
// своим коротким мьютексом (порядок захвата: шарды, затем счётчик).
Response Service::submit_all(const std::vector<Batch::Item>& items) {
    struct Group {
        std::vector<std::size_t> items;   // номера элементов пакета
        std::vector<std::pair<std::string_view, Task>> tasks;
        std::vector<TaskId> ids;
        std::map<TaskId, State> added;
    };
    // Этап 12: предел тела — из конфигурации, одна версия на весь пакет.
    const std::size_t max_body = config_.get().max_body;
    for (const Batch::Item& item : items) {
        if (max_body != 0 && item.body.size() > max_body) {
            throw TaskQError(std::format("task body is {} bytes, max-body is {}", item.body.size(), max_body));
        }
    }
    std::vector<PayloadPtr> payloads;
    payloads.reserve(items.size());
    std::map<std::size_t, Group> groups;   // по номеру шарда, по возрастанию
    for (std::size_t i = 0; i < items.size(); ++i) {
        payloads.push_back(make_payload(items[i].body));
        groups[shards_.shard_of(items[i].queue)].items.push_back(i);
    }
    std::vector<std::size_t> indices;
    indices.reserve(groups.size());
    for (const auto& [index, group] : groups) {
        indices.push_back(index);
    }

    return shards_.with_shards(std::move(indices), [&](Shards::Locked& locked) {
        // Все очереди — до первого изменения: постановка в несуществующую
        // очередь второго шарда не должна оставить задач в первом.
        for (const auto& [index, group] : groups) {
            const TaskStore& store = locked.shard(index).store;
            for (const std::size_t i : group.items) {
                if (!store.contains(items[i].queue)) {
                    throw UnknownQueueError(std::string(items[i].queue));
                }
            }
        }
        const TaskId first = reserve_ids(items.size());
        for (auto& [index, group] : groups) {
            for (const std::size_t i : group.items) {
                const TaskId id = first + i;
                // Этап 7: пара строится на месте — piecewise_construct
                // передаёт аргументы конструкторам обоих полей.
                group.tasks.emplace_back(std::piecewise_construct, std::forward_as_tuple(items[i].queue),
                                         std::forward_as_tuple(id, std::move(payloads[i]), items[i].priority,
                                                               clock_->wall()));
                group.ids.push_back(id);
                group.added.emplace(id, State::Pending);
            }
        }

        std::vector<TaskId> indexed;
        indexed.reserve(items.size());
        std::vector<std::size_t> submitted;
        submitted.reserve(groups.size());
        try {
            for (const auto& [index, group] : groups) {
                for (const TaskId added : group.ids) {
                    directory_.insert(added, index);
                    indexed.push_back(added);
                }
            }
            for (auto& [index, group] : groups) {
                locked.shard(index).store.submit_batch(std::move(group.tasks));
                submitted.push_back(index);
            }
        } catch (...) {
            for (const std::size_t index : submitted) {
                for (const TaskId added : groups.at(index).ids) {
                    locked.shard(index).store.discard(added);
                }
            }
            for (const TaskId added : indexed) {
                directory_.erase(added);
            }
            throw;
        }
        for (auto& [index, group] : groups) {
            locked.shard(index).states.admit(group.added);
        }
        const TaskId end = first + items.size();
        // Этап 8: iota вместо цикла со счётчиком — номера новых задач подряд.
        std::ranges::for_each(std::views::iota(first, end), [this](TaskId added) {
            record(added, "-", State::Pending);
        });
        // Этап 10: по событию на задачу, в порядке номеров.
        for (std::size_t i = 0; i < items.size(); ++i) {
            raise([&] { return TaskSubmitted{first + i, std::string(items[i].queue), items[i].priority}; });
        }
        Metrics::add(metrics_.submitted, items.size());
        if (items.size() == 1) {
            return Response{true, "OK id=" + std::to_string(first)};
        }
        return Response{true, "OK ids=" + std::to_string(first) + ".." + std::to_string(end - 1)};
    });
}

// --- Выдача и аренды ---------------------------------------------------------

// Выдача задачи воркеру — с сильной гарантией. Наивный порядок «забрать из
// очереди, потом записать в leases» терял бы задачу при нехватке памяти на
// узел map: из очереди она уже ушла, в аренду не попала. Поэтому место в
// leases готовится заранее, и задача переезжает в него перемещением,
// которое не бросает.
//
// Этап 11: воркер ищется в реестре до шарда, под разделяемым замком
// реестра; дальше вся выдача — под замком шарда очереди. Два воркера,
// одновременно выбирающие из одной очереди, получат разные задачи: front_id
// и take — под одним замком.
Response Service::poll(QueueName queue, std::optional<WorkerName> holder) {
    std::shared_ptr<Worker> worker;
    if (holder) {
        const std::shared_lock lock(workers_mutex_);
        const auto it = workers_.find(holder->name);
        if (it == workers_.end()) {
            throw UnknownWorkerError(std::string(holder->name));
        }
        worker = it->second;
    }

    return shards_.with_shard(shards_.shard_of(queue.name), [&](Shard& shard) {
        // Одно «сейчас» на всю команду: между front_id и take время не
        // должно сдвинуться так, чтобы выбор поменялся.
        const Instant now = clock_->now();
        // Этап 8: отложенные задачи, которым пора, — обратно в очереди. До
        // подготовки аренды: возврат может бросить, и тогда аренды ещё нет.
        shard.store.promote_due(now);
        const auto id = shard.store.front_id(queue.name, now);   // нет очереди — UnknownQueueError
        if (!id) {
            return Response{true, "(empty)"};   // пустая очередь — не ошибка
        }
        shard.states.require(*id, State::Leased);

        // Подготовка: узел map и копии строк. Здесь может бросить, но
        // очередь ещё не тронута.
        Lease prepared{Task{}, std::string(queue.name), std::nullopt, std::string()};
        if (worker) {
            prepared.holder = std::weak_ptr<Worker>(worker);
            prepared.holder_name = worker->name();
        }
        prepared.expires = now + config_.get().lease_timeout;   // этап 12: из CONFIG
        const auto slot = shard.leases.try_emplace(*id, std::move(prepared)).first;
        try {
            shard.lease_deadlines.emplace(slot->second.expires, *id);
        } catch (...) {
            shard.leases.erase(slot);
            throw;
        }

        // Фиксация: ни одна операция ниже не бросает.
        slot->second.task = std::move(*shard.store.take(queue.name, now));
        shard.states.commit(*id, State::Leased);
        record(*id, name(State::Pending), State::Leased);
        raise([&] { return TaskLeased{*id, slot->second.holder_name}; });
        return Response{true, std::format("id={} {}", *id, slot->second.task.to_string())};
    });
}

void Service::return_lease(Shard& shard, TaskId id, std::string_view reason) {
    // Возврат аренды: задача встаёт в конец своей очереди. Сначала копия в
    // очередь — если она бросит, аренда цела; затем удаление аренды, которое
    // не бросает.
    //
    // Этап 11: тот же require, что у ACK, и под тем же замком шарда.
    // Сборщик — такой же участник гонки, как воркеры: если ACK успел раньше,
    // задача уже Done, и require бросит, а не вернёт выполненную задачу в
    // очередь.
    shard.states.require(id, State::Pending);
    const auto lease = shard.leases.find(id);
    shard.store.submit(lease->second.queue, lease->second.task);
    end_lease(shard, id);
    shard.states.commit(id, State::Pending);
    record(id, name(State::Leased), State::Pending);
    raise([&] { return TaskReturned{id, std::string(reason)}; });
}

void Service::end_lease(Shard& shard, TaskId id) noexcept {
    const auto lease = shard.leases.find(id);
    if (lease == shard.leases.end()) {
        return;
    }
    shard.lease_deadlines.erase({lease->second.expires, id});
    shard.leases.erase(lease);
}

void Service::require_holder(const Shard& shard, TaskId id, const std::optional<WorkerName>& worker) {
    if (!worker) {
        return;   // без имени — как до этапа 11: подтверждает тот, кто знает номер
    }
    const Lease& lease = shard.leases.at(id);
    if (lease.holder_name != worker->name) {
        throw LeaseLostError(id, std::string(worker->name), lease.holder_name);
    }
}

// --- Сборщик аренд -----------------------------------------------------------

// Истёкшие аренды шарда — не перебор: начало индекса по сроку до now,
// upper_bound за O(log n) и k нужных записей. Брошенные аренды тоже там:
// GONE переносит их срок на «сейчас» (Service::gone).
//
// Каждая задача возвращается с сильной гарантией, весь шард — с базовой:
// если на пятой задаче кончится память, первые четыре уже в очередях.
Service::Reaped Service::reap_shard(Shard& shard, Instant now) {
    const std::vector<TaskId> expired = std::ranges::to<std::vector<TaskId>>(
        std::ranges::subrange(shard.lease_deadlines.begin(),
                              shard.lease_deadlines.upper_bound({now, std::numeric_limits<TaskId>::max()})) |
        std::views::values);
    Reaped reaped;
    for (const TaskId id : expired) {
        // Этап 10: брошенная и просроченная одновременно называется
        // брошенной: держателя нет, и это важнее срока.
        return_lease(shard, id, shard.leases.at(id).abandoned() ? "abandoned" : "expired");
        ++reaped.returned;
        Metrics::add(metrics_.expired);
    }
    reaped.promoted = shard.store.promote_due(now);
    return reaped;
}

std::optional<Service::Reaped> Service::reap_now() {
    // Balking: exchange атомарно ставит флаг и возвращает прежний. Был
    // поднят — сборка уже идёт, и вторая не нужна: идущая и так вернёт всё,
    // чему пора. Guarded Suspension заставил бы второй вызов ждать конца
    // первой — ждать незачем.
    if (reaping_.exchange(true)) {
        ++balked_;
        return std::nullopt;
    }
    struct Lowered {
        std::atomic<bool>& flag;
        ~Lowered() { flag.store(false); }
    } const lowered{reaping_};

    const Instant now = clock_->now();
    Reaped total;
    shards_.for_each_shard([&](std::size_t, Shard& shard) {
        const Reaped reaped = reap_shard(shard, now);
        total.returned += reaped.returned;
        total.promoted += reaped.promoted;
    });
    return total;
}

void Service::start_reaper(std::chrono::milliseconds period) {
    reaper_ = std::jthread([this, period](std::stop_token stop) {
        std::unique_lock lock(reaper_mutex_);
        while (!stop.stop_requested()) {
            // Просыпается по таймеру или по запросу остановки — сразу.
            reaper_wake_.wait_for(lock, stop, period, [] { return false; });
            if (stop.stop_requested()) {
                break;
            }
            lock.unlock();
            try {
                static_cast<void>(reap_now());
            } catch (...) {
                // Нехватка памяти посреди сборки: вернувшееся уже в очередях,
                // остальное вернёт следующий проход.
            }
            lock.lock();
        }
    });
}

// --- Журнал ------------------------------------------------------------------

void Service::record(TaskId id, std::string_view from, State to) {
    if (log_) {
        std::string line = std::to_string(id) + '\t' + std::string(from) + '\t' + std::string(name(to));
        const std::lock_guard lock(journal_mutex_);
        log_->append(line);
    }
}

// --- Команды ---------------------------------------------------------

Response Service::create(QueueName queue) {
    return shards_.with_shard(shards_.shard_of(queue.name), [&](Shard& shard) {
        const bool created = shard.store.create_queue(std::string(queue.name));
        return Response{true, created ? "OK" : "OK, already exists"};
    });
}

// SUBMIT <queue> [prio=N] <body...>: необязательный именованный приоритет
// перед телом, затем Tail.
Response Service::submit(QueueName queue, std::optional<Priority> priority, Tail body) {
    return submit_all({Batch::Item{queue.name, priority ? priority->value : 0, body.text}});
}

Response Service::submit_batch(Batch batch) {
    return submit_all(batch.items);
}

// Этап 11: проверка состояния и его смена — одна операция под замком шарда
// задачи (with_task). Два воркера, одновременно подтверждающие одну
// задачу: первый переводит Leased -> Done, второй под тем же замком видит
// Done и получает InvalidTransitionError — не «задачи нет», а «она уже
// done» (тест StateRace.TwoAcksOneWins).
Response Service::ack(TaskId id, std::optional<WorkerName> worker) {
    return with_task(id, [&](Shard& shard) {
        shard.states.require(id, State::Done);
        require_holder(shard, id, worker);
        end_lease(shard, id);
        shard.states.commit(id, State::Done);
        shard.failures.erase(id);
        Metrics::add(metrics_.completed);
        record(id, name(State::Leased), State::Done);
        raise([&] { return TaskCompleted{id}; });
        return Response{true, "OK"};
    });
}

// Этап 9: FAIL спрашивает политику повторов. Попытки остались — задача
// возвращается в свою очередь и откладывается на паузу политики: Leased ->
// Pending, как у RELEASE. Не осталось — Leased -> Failed.
Response Service::fail(TaskId id, std::optional<WorkerName> worker) {
    return with_task(id, [&](Shard& shard) {
        shard.states.require(id, State::Failed);   // FAIL — только для выданной задачи
        require_holder(shard, id, worker);
        const RetryPolicy retry = config_.get().retry;   // этап 12: одна версия на команду
        const auto known = shard.failures.find(id);
        const std::uint32_t failed = (known == shard.failures.end() ? 0 : known->second) + 1;
        if (const auto pause = retry.retry_after(failed)) {
            // Место под счётчик — до изменений; если возврат бросит, только
            // что созданный счётчик убирается.
            const auto [counter, created] = shard.failures.try_emplace(id, 0);
            try {
                return_lease(shard, id, std::format("retry {} of {}", failed + 1, retry.attempts()));
            } catch (...) {
                if (created) {
                    shard.failures.erase(counter);
                }
                throw;
            }
            counter->second = failed;
            // Пауза: задача уже в очереди. Если отложить её не выйдет, она
            // останется готовой без паузы — задача не потеряна.
            shard.store.delay(id, clock_->now() + *pause);
            return Response{true, std::format("OK, retry {} of {} in {}s", failed + 1, retry.attempts(),
                                              pause->count())};
        }
        end_lease(shard, id);
        shard.states.commit(id, State::Failed);
        shard.failures.erase(id);
        Metrics::add(metrics_.failed);
        record(id, name(State::Leased), State::Failed);
        raise([&] { return TaskFailed{id, std::format("attempt {} of {}", failed, retry.attempts())}; });
        return Response{true, "OK"};
    });
}

Response Service::release(TaskId id, std::optional<WorkerName> worker) {
    return with_task(id, [&](Shard& shard) {
        shard.states.require(id, State::Pending);
        require_holder(shard, id, worker);
        return_lease(shard, id, "released");
        return Response{true, "OK"};
    });
}

Response Service::status(TaskId id) const {
    return with_task(id, [&](const Shard& shard) {
        const State state = shard.states.state_of(id);
        if (state == State::Pending) {
            // Задача в состоянии Pending обязана лежать в очереди.
            std::string text = "pending in " + shard.store.queue_of(id).value();
            const Instant now = clock_->now();
            if (const auto until = shard.store.not_before(id); until && *until > now) {
                const auto left = std::chrono::ceil<std::chrono::seconds>(*until - now);
                text += std::format(", delayed for {}s", left.count());
            }
            return Response{true, std::move(text)};
        }
        if (state == State::Leased) {
            const Lease& lease = shard.leases.at(id);
            if (!lease.holder) {
                return Response{true, std::string("leased")};
            }
            return Response{true, "leased by " + lease.holder_name + (lease.abandoned() ? " (abandoned)" : "")};
        }
        return Response{true, std::string(name(state))};
    });
}

Response Service::type_of(TaskId id) const {
    return with_task(id, [&](const Shard& shard) {
        const State state = shard.states.state_of(id);
        if (state == State::Pending) {
            return Response{true, std::string(shard.store.find(id)->get().type_name())};
        }
        if (state == State::Leased) {
            return Response{true, std::string(shard.leases.at(id).task.type_name())};
        }
        // Тело завершённой задачи не хранится.
        throw WrongStateError(id, state, "TYPE");
    });
}

Response Service::bump(TaskId id, std::optional<std::int64_t> step) {
    return with_task(id, [&](Shard& shard) {
        // BUMP меняет только ожидающую задачу.
        shard.states.require_state(id, State::Pending, "BUMP");
        Task& task = shard.store.find(id)->get();
        NumericPayload* const number = task.as<NumericPayload>();
        if (number == nullptr) {
            throw TypeMismatchError(id, "number", std::string(task.type_name()));
        }
        // Сначала вычисляем, потом присваиваем: бросок из checked_add
        // оставляет значение прежним.
        number->set_value(checked_add(id, number->value(), step.value_or(1)));
        return Response{true, std::to_string(number->value())};
    });
}

Response Service::add_worker(WorkerName worker) {
    // lower_bound находит место, и воркер строится, только если его нет;
    // emplace_hint вставляет в найденное место без второго поиска.
    const std::unique_lock lock(workers_mutex_);
    const auto place = workers_.lower_bound(worker.name);
    if (place != workers_.end() && place->first == worker.name) {
        return Response{true, "OK, already registered"};
    }
    const std::string name(worker.name);
    workers_.emplace_hint(place, name, std::make_shared<Worker>(name));
    // relaxed: изменение — под мьютексом реестра, а читающему STATS нужно
    // только само число (комментарий к Metrics).
    metrics_.workers.fetch_add(1, std::memory_order_relaxed);
    return Response{true, "OK"};
}

// Реестр перестаёт владеть воркером, и его аренды становятся брошенными.
//
// Этап 11: сборщик опрашивает только индекс аренд по сроку, а брошенность —
// не время. Поэтому GONE сам переносит срок аренд ушедшего воркера на
// «сейчас»: ближайший проход сборщика найдёт их в начале индекса. Перебор
// аренд здесь, в редкой команде, а не в сборщике, который работает
// несколько раз в секунду. Перенос узла дерева — extract и insert, без
// выделения памяти.
//
// Воркера сравнивают по владельцу (owner_before), а не по имени: новый
// воркер с тем же именем, зарегистрированный после GONE, своих аренд не
// теряет. POLL, успевший взять воркера из реестра до GONE, получит аренду с
// уже ушедшим держателем; её вернёт обычный срок аренды.
Response Service::gone(WorkerName worker) {
    std::shared_ptr<Worker> leaving;
    {
        const std::unique_lock lock(workers_mutex_);
        const auto it = workers_.find(worker.name);
        if (it == workers_.end()) {
            throw UnknownWorkerError(std::string(worker.name));
        }
        leaving = std::move(it->second);
        workers_.erase(it);
        metrics_.workers.fetch_sub(1, std::memory_order_relaxed);
    }
    const Instant now = clock_->now();
    shards_.for_each_shard([&](std::size_t, Shard& shard) {
        for (auto& [id, lease] : shard.leases) {
            const bool held_by_leaving =
                lease.holder && !lease.holder->owner_before(leaving) && !leaving.owner_before(*lease.holder);
            if (!held_by_leaving || lease.expires <= now) {
                continue;
            }
            auto node = shard.lease_deadlines.extract({lease.expires, id});
            lease.expires = now;
            node.value() = {now, id};
            shard.lease_deadlines.insert(std::move(node));
        }
    });
    return Response{true, "OK"};
}

Response Service::reap() {
    const auto reaped = reap_now();
    if (!reaped) {
        return Response{true, "OK, reap already running"};
    }
    std::string text = "OK returned=" + std::to_string(reaped->returned);
    if (reaped->promoted != 0) {
        text += ", promoted=" + std::to_string(reaped->promoted);
    }
    return Response{true, std::move(text)};
}

// LIST <queue> [prio>=N] [type=K] [limit=N] [after=P.S]. Этап 8: с курсором.
//
// Этап 11: ответ собирается под замком шарда. list_page отдаёт ссылки на
// задачи в дереве очереди; отпусти замок до форматирования — и POLL из
// другого потока заберёт задачу, пока мы её печатаем.
Response Service::list(QueueName queue, std::optional<MinPriority> min_priority, std::optional<Kind> kind,
                       std::optional<Limit> limit, std::optional<After> after) const {
    return shards_.with_shard_shared(shards_.shard_of(queue.name), [&](const Shard& shard) {
        const auto page = shard.store.list_page(
            queue.name, min_priority ? min_priority->value : 0,
            [&kind](const Task& task) { return !kind || task.type_name() == kind->name; },
            limit ? limit->value : default_list_limit,
            after ? std::optional(TaskKey{after->priority, after->seq, std::string()}) : std::nullopt);
        if (page.tasks.empty()) {
            return Response{true, "(empty)"};
        }
        std::string text = std::ranges::to<std::string>(
            page.tasks | std::views::transform([](const Task& task) { return line_of(task); }) |
            std::views::join_with('\n'));
        if (page.more) {
            const Task& last = page.tasks.back();
            text += std::format("\n(more: after={}.{})", last.priority(), last.sequence());
        }
        return Response{true, std::move(text)};
    });
}

// --- Домашнее задание этапа 6 -------------------------------------------

// DELAY <id> <delay>: не выдавать задачу раньше «сейчас + задержка».
Response Service::delay(TaskId id, std::chrono::seconds by) {
    return with_task(id, [&](Shard& shard) {
        shard.states.require_state(id, State::Pending, "DELAY");
        shard.store.delay(id, clock_->now() + by);
        return Response{true, std::format("OK, delayed for {}s", by.count())};
    });
}

// PEEK <queue>: что выдал бы POLL прямо сейчас, без выдачи.
Response Service::peek(QueueName queue) const {
    return shards_.with_shard_shared(shards_.shard_of(queue.name), [&](const Shard& shard) {
        const auto next = shard.store.peek(queue.name, clock_->now());
        if (!next) {
            return Response{true, "(empty)"};
        }
        return Response{true, line_of(*next)};
    });
}

// INFO <id>: когда задача поставлена — по системным часам, в UTC.
Response Service::info(TaskId id) const {
    return with_task(id, [&](const Shard& shard) {
        const State state = shard.states.state_of(id);
        const Task* task = nullptr;
        if (state == State::Pending) {
            task = &shard.store.find(id)->get();
        } else if (state == State::Leased) {
            task = &shard.leases.at(id).task;
        } else {
            throw WrongStateError(id, state, "INFO");
        }
        const auto submitted = std::chrono::floor<std::chrono::seconds>(task->created_at());
        const auto failures = shard.failures.find(id);
        return Response{true, std::format("id={} {} submitted {:%FT%TZ} failures={}", id, name(state), submitted,
                                          failures == shard.failures.end() ? 0u : failures->second)};
    });
}

// --- Этап 11: PURGE в фоне ----------------------------------------------------

// Снять все ожидающие задачи очереди — готовые и отложенные; каждая
// переходит в Cancelled. Выданные воркерам задачи не трогаются.
//
// Сильная гарантия: проверки переходов — до изменений; затем очередь
// отдаётся целиком обменом (не бросает), и переходы фиксируются commit (не
// бросает).
std::size_t Service::purge_queue(Shard& shard, std::string_view queue) {
    std::ranges::for_each(shard.store.pending_ids(queue),
                          [&](TaskId id) { shard.states.require(id, State::Cancelled); });
    const std::vector<Task> removed = shard.store.purge(queue);
    for (const Task& task : removed) {
        shard.states.commit(task.id(), State::Cancelled);
        shard.failures.erase(task.id());
    }
    for (const Task& task : removed) {
        record(task.id(), name(State::Pending), State::Cancelled);
        raise([&] { return TaskCancelled{task.id()}; });
    }
    return removed.size();
}

// Почему не std::async. С политикой по умолчанию (async | deferred)
// реализация вправе выбрать deferred, и тогда задача выполнится синхронно —
// в том потоке и в тот момент, когда кто-то позовёт get. Клиент получил бы
// «OK, purging» и никакой очистки, пока не спросит итог, — асинхронность
// мнимая, причём непредсказуемо. С явным std::launch::async future из
// std::async в деструкторе ждёт завершения задачи, и забытый future
// превратил бы PURGE обратно в синхронный. Поэтому явный поток std::jthread
// и std::promise: поток — у сервиса, итог — у того, кто держит future.
std::future<std::size_t> Service::purge_async(std::string_view queue) {
    // Balking — первым делом, до шарда: идущая очистка держит замок шарда, и
    // проверка очереди под ним заставила бы второй PURGE ждать конца первой,
    // а он должен отказаться сразу (тест Purge.AnswersAtOnceAndCountsLater).
    const auto running = [&] {
        const auto known = purges_.find(queue);
        return known != purges_.end() && known->second.running;
    };
    {
        const std::lock_guard lock(purge_mutex_);
        if (running()) {
            return {};
        }
    }
    const std::size_t index = shards_.shard_of(queue);
    shards_.with_shard_shared(index, [&](const Shard& shard) {
        if (!shard.store.contains(queue)) {
            throw UnknownQueueError(std::string(queue));
        }
    });

    const std::lock_guard lock(purge_mutex_);
    if (running()) {
        return {};   // другой PURGE успел, пока мы проверяли очередь
    }
    std::promise<std::size_t> promise;
    std::future<std::size_t> result = promise.get_future();
    purges_.insert_or_assign(std::string(queue), PurgeState{});
    // Прошлый поток этой очереди уже закончил (running == false): его join
    // мгновенный.
    purgers_.insert_or_assign(
        std::string(queue), std::jthread([this, index, name = std::string(queue), done = std::move(promise)]() mutable {
            std::size_t purged = 0;
            std::string error;
            std::exception_ptr failure;
            try {
                purged = shards_.with_shard(index, [&](Shard& shard) { return purge_queue(shard, name); });
            } catch (const std::exception& e) {
                error = e.what();
                failure = std::current_exception();
            }
            {
                const std::lock_guard state_lock(purge_mutex_);
                purges_.insert_or_assign(name, PurgeState{false, purged, error});
            }
            if (failure) {
                done.set_exception(failure);
            } else {
                done.set_value(purged);
            }
        }));
    return result;
}

// PURGE <queue>: подтверждение сразу, итог — PURGED <queue>.
Response Service::purge(QueueName queue) {
    if (!purge_async(queue.name).valid()) {
        return Response{true, std::format("OK, purge of {} already running", queue.name)};
    }
    return Response{true, std::format("OK, purging {}", queue.name)};
}

Response Service::purged(QueueName queue) {
    const std::lock_guard lock(purge_mutex_);
    const auto it = purges_.find(queue.name);
    if (it == purges_.end()) {
        return Response{true, std::format("no purge of {}", queue.name)};
    }
    if (it->second.running) {
        return Response{true, "purging"};
    }
    if (!it->second.error.empty()) {
        return Response{false, "purge failed: " + it->second.error};
    }
    return Response{true, std::format("OK purged={}", it->second.purged)};
}

// --- Этап 11: MOVE ------------------------------------------------------------

// MOVE <id> <queue>: ожидающая задача встаёт в конец другой очереди, с
// прежним приоритетом и прежним сроком, если отложена. Очередь может быть в
// другом шарде — тогда команда держит два шарда сразу (with_shards).
//
// Одна очередь или две в одном шарде — один замок: move_to хранилища, без
// копии задачи. Разные шарды — сильная гарантия так: копия задачи ставится в
// целевой шард (может бросить, исходный не тронут), затем исходная копия
// убирается discard, состояние переезжает узлом, номер шарда в индексе
// меняется на месте — ничто из этого не бросает.
Response Service::move(TaskId id, QueueName queue) {
    const std::size_t target = shards_.shard_of(queue.name);
    for (;;) {
        const auto source = directory_.find(id);
        if (!source) {
            throw UnknownTaskError(id);
        }
        std::vector<std::size_t> indices{*source};
        if (target != *source) {
            indices.push_back(target);
        }
        std::optional<Response> done =
            shards_.with_shards(std::move(indices), [&](Shards::Locked& locked) -> std::optional<Response> {
                Shard& from = locked.shard(*source);
                if (!from.states.contains(id)) {
                    return std::nullopt;   // уехала, пока мы ждали замков
                }
                from.states.require_state(id, State::Pending, "MOVE");
                if (target == *source) {
                    from.store.move_to(id, queue.name);
                    return Response{true, "OK"};
                }
                Shard& to = locked.shard(target);
                if (!to.store.contains(queue.name)) {
                    throw UnknownQueueError(std::string(queue.name));
                }
                const auto until = from.store.not_before(id);
                to.store.submit(queue.name, from.store.find(id)->get());
                try {
                    if (until) {
                        to.store.delay(id, *until);
                    }
                    if (const auto failed = from.failures.find(id); failed != from.failures.end()) {
                        to.failures.insert_or_assign(id, failed->second);
                    }
                } catch (...) {
                    to.store.discard(id);
                    throw;
                }
                from.store.discard(id);
                from.failures.erase(id);
                std::map<TaskId, State> moved = from.states.release(id);
                to.states.admit(moved);
                directory_.relocate(id, target);
                return Response{true, "OK"};
            });
        if (done) {
            return std::move(*done);
        }
    }
}

// --- Этап 12: STATS и CONFIG ---------------------------------------------------

Response Service::stats() const {
    return Response{true, metrics_.to_string()};
}

// CONFIG GET — текущая версия; CONFIG SET name value — новая. Новая строится
// целиком и публикуется одной записью указателя с release
// (Published::update): поток, читающий конфигурацию в это время, видит
// прежнюю версию или новую, но не смесь их полей. Связка «прочитать,
// изменить, опубликовать» — под мьютексом писателей: два CONFIG SET разных
// полей иначе потеряли бы одно из изменений. Это ровно тот случай, когда
// несколько полей не заменить одним атомиком.
Response Service::config(std::string_view action, std::optional<std::string_view> name,
                         std::optional<std::string_view> value) {
    if (action == "GET" && !name) {
        return Response{true, config_.get().to_string()};
    }
    if (action == "SET" && name && value) {
        std::optional<std::string> problem;
        config_.update([&](RuntimeConfig& next) {
            problem = set_field(next, *name, *value);
            return !problem;
        });
        if (problem) {
            throw TaskQError(*problem);
        }
        return Response{true, "OK"};
    }
    throw TaskQError("usage: CONFIG GET | CONFIG SET <name> <value>");
}

Response Service::execute(std::string_view line) {
    return commands().bind(line)(*this);
}

}  // namespace taskq
