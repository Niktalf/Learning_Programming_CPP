#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <semaphore>
#include <set>
#include <shared_mutex>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "taskq/clock.hpp"
#include "taskq/convert.hpp"
#include "taskq/events.hpp"
#include "taskq/journal.hpp"
#include "taskq/lifecycle.hpp"
#include "taskq/ms_queue.hpp"
#include "taskq/published.hpp"
#include "taskq/registry.hpp"
#include "taskq/retry_policy.hpp"
#include "taskq/runtime.hpp"
#include "taskq/sharded.hpp"
#include "taskq/state.hpp"
#include "taskq/task_directory.hpp"
#include "taskq/task_store.hpp"
#include "taskq/worker.hpp"

namespace taskq {

inline constexpr std::size_t default_list_limit = 20;

// Сервис очереди: хранилище ожидающих задач, выданные воркерам задачи и
// состояние каждой задачи по автомату из state.hpp.
//
// Состояние хранится в одном месте — Lifecycle (этап 9), — и меняется только
// через него: так все переходы проходят через allowed(). Где лежит сама
// задача, следует из состояния: Pending — в очереди, Leased — в аренде,
// Done и Failed — нигде, тело больше не нужно.
//
// Этап 11: сервис потокобезопасен — execute можно вызывать из любого числа
// потоков. Всё, что относится к очереди, лежит в шарде этой очереди: её
// задачи, их аренды, их состояния и счётчики провалов. Переход состояния —
// проверка и фиксация — выполняется целиком под замком шарда (атомарность
// перехода, docs/concurrency.md). Что под каким замком — там же.
//
// Сервис не перемещается: мьютексы и фоновые потоки. Точка сборки отдаёт
// его по unique_ptr.
class Service {
public:
    // Этап 9: все зависимости — снаружи. Хранилище приходит готовым (с
    // индексом по номеру), часы и журнал — портами IClock и ILogSink,
    // политика повторов — значением, издатель событий — портом (этап 10).
    //
    // Этап 11: одно хранилище — один шард, всё под одним мьютексом. Так
    // работают тесты прошлых этапов, и это базовая линия замера.
    explicit Service(TaskStore store = TaskStore(), const IClock& clock = system_clocks(),
                     std::unique_ptr<ILogSink> log = nullptr, RetryPolicy retry = RetryPolicy(),
                     std::unique_ptr<IEventPublisher> events = nullptr);

    // Этап 11: по хранилищу на шард. stripes — полос индекса «номер →
    // шард» (TaskDirectory).
    Service(std::vector<TaskStore> shards, const IClock& clock, std::unique_ptr<ILogSink> log,
            RetryPolicy retry, std::unique_ptr<IEventPublisher> events,
            std::size_t stripes = TaskDirectory::default_stripes);

    Service(const Service&) = delete;
    Service& operator=(const Service&) = delete;
    // Останавливает сборщик аренд и дожидается фоновых PURGE.
    ~Service();

    // Разбор и исполнение одной строки. Ошибки бросаются: ошибка разбора —
    // ParseError с подсказкой «usage: …», ошибка исполнения — обёрнутая в
    // звено контекста «while executing …» (std::throw_with_nested). Ловит их
    // граница handle.
    [[nodiscard]] Response execute(std::string_view line);

    // Этап 6: все команды сервиса — в одном реестре. Обработчики — методы
    // Service; добавить команду — одна строка регистрации в
    // application/src/commands.cpp и метод в разделе «Команды» ниже.
    [[nodiscard]] static const CommandRegistry<Service>& commands();

    [[nodiscard]] std::size_t shard_count() const noexcept { return shards_.shard_count(); }
    [[nodiscard]] std::size_t shard_of(std::string_view queue) const noexcept { return shards_.shard_of(queue); }
    [[nodiscard]] std::string_view engine_name() const;

    // Чтение хранилища шарда очереди под его замком — для тестов и
    // демонстрации (DEMO). fn получает константное хранилище; ссылки из
    // него наружу не выносить.
    template <class F>
    decltype(auto) inspect(std::string_view queue, F&& fn) const {
        return shards_.with_shard_shared(shards_.shard_of(queue),
                                         [&](const Shard& shard) -> decltype(auto) { return fn(shard.store); });
    }

    // Обход хранилищ всех шардов по одному, под замком каждого.
    template <class F>
    void for_each_store(F&& fn) const {
        shards_.for_each_shard([&](std::size_t, const Shard& shard) { fn(shard.store); });
    }

    // Сколько событий не удалось опубликовать: издатель бросил или не
    // хватило памяти на само событие. Переход при этом выполнен — задача в
    // том состоянии, которое сказал ответ (docs/events.md).
    [[nodiscard]] std::size_t lost_events() const noexcept { return lost_events_.load(); }

    // Этап 8: срок аренды. Задача, выданная POLL, должна быть подтверждена
    // (ACK, FAIL) или возвращена (RELEASE) за это время; иначе сборщик вернёт
    // её в очередь. Поиск истёкших аренд — по индексу по сроку, без перебора.
    // Задаётся до того, как сервисом начали пользоваться потоки.
    //
    // Этап 12: срок — поле конфигурации (CONFIG SET lease-timeout); этот метод
    // публикует её новую версию и безопасен из любого потока.
    static constexpr std::chrono::seconds default_lease_timeout{300};
    void set_lease_timeout(std::chrono::seconds timeout) {
        config_.update([timeout](RuntimeConfig& next) {
            next.lease_timeout = timeout;
            return true;
        });
    }

    // --- Этап 12: поток издателя и очередь уведомлений --------------------
    //
    // После start_notifier события не публикуются под замком шарда, а
    // кладутся в очередь Майкла–Скотта без блокировок (ms_queue.hpp). Много
    // производителей — потоки команд, сборщик, PURGE; один потребитель — поток
    // издателя, который и вызывает IEventPublisher. Порядок событий одной
    // задачи сохраняется: событие ставится в очередь под замком шарда задачи,
    // очередь — FIFO, потребитель один.
    //
    // Что это даёт: издатель больше не вызывается под замком шарда, и
    // медленный адаптер брокера не останавливает команды (этап 11,
    // docs/concurrency.md, «Издатель один на все шарды»). Без start_notifier —
    // как на этапе 11, публикация под замком: так работают тесты прошлых
    // этапов, которые смотрят события сразу после команды.
    //
    // Вызывается до того, как сервисом начали пользоваться потоки.
    void start_notifier();

    // Дождаться, пока поток издателя отдаст издателю всё, что поставлено в
    // очередь до вызова. Для тестов и завершения.
    void wait_published() const noexcept;

    [[nodiscard]] const Metrics& metrics() const noexcept { return metrics_; }

    // --- Этап 11: фоновый сборщик аренд ------------------------------------
    //
    // Возврат в очереди задач с истёкшей и с брошенной арендой и отложенных
    // задач, которым пора. Обходит шарды по одному. Balking (домашнее
    // задание): если сборка уже идёт — из потока сборщика или командой REAP,
    // — второй вызов сразу возвращает nullopt, не дожидаясь первой и не
    // запуская вторую.
    struct Reaped {
        std::size_t returned = 0;
        std::size_t promoted = 0;
    };
    std::optional<Reaped> reap_now();

    // Поток std::jthread, который раз в period вызывает reap_now. Спит на
    // condition_variable_any::wait_for со stop_token: деструктор сервиса
    // будит его сразу, а не через period.
    void start_reaper(std::chrono::milliseconds period);

    // Сколько раз сборщик отказался от запуска, потому что сборка уже шла.
    [[nodiscard]] std::size_t balked_reaps() const noexcept { return balked_.load(); }

    // --- Этап 11: асинхронный результат PURGE -----------------------------
    //
    // Очистка очереди в своём потоке. Клиент получает future сразу, число
    // снятых задач — когда работа закончена. Пустой future — очистка этой
    // очереди уже идёт (Balking); нет очереди — UnknownQueueError сразу.
    [[nodiscard]] std::future<std::size_t> purge_async(std::string_view queue);

private:
    // Выданная задача помнит очередь, из которой пришла, — возврат аренды
    // ставит её обратно туда же, — и держателя аренды.
    //
    // Держатель — weak_ptr: задача не удерживает воркера в живых. Исчез
    // воркер — weak_ptr истёк, и задача брошена.
    //
    // Пустой optional — анонимная аренда, POLL без имени воркера.
    struct Lease {
        Task task;
        std::string queue;
        std::optional<std::weak_ptr<Worker>> holder;
        std::string holder_name;   // имя остаётся, даже когда воркера уже нет
        Instant expires{};         // этап 8: срок аренды, ключ в lease_deadlines; этап 9 — монотонный

        [[nodiscard]] bool abandoned() const noexcept { return holder && holder->expired(); }
    };

    // Этап 11: шард — очереди одной группы и всё о задачах этих очередей.
    struct Shard {
        explicit Shard(TaskStore s) : store(std::move(s)) {}

        TaskStore store;
        Lifecycle states;   // этап 9: состояния и проверка переходов — в одной точке
        // Этап 9: сколько раз задачу проваливали — для политики повторов.
        std::map<TaskId, std::uint32_t> failures;
        std::map<TaskId, Lease> leases;
        // Этап 8: индекс аренд по сроку — пары «когда истекает, номер».
        // Истёкшие — начало дерева до now, без перебора всех аренд.
        std::set<std::pair<Instant, TaskId>> lease_deadlines;
    };
    using Shards = Sharded<Shard>;

    // --- Команды. Каждая — метод с аргументами нужных типов; реестр
    // разбирает строку по сигнатуре. Константный метод — команда, которая
    // только читает. -------------------------------------------------------
    Response create(QueueName queue);
    Response submit(QueueName queue, std::optional<Priority> priority, Tail body);
    Response submit_batch(Batch batch);
    Response poll(QueueName queue, std::optional<WorkerName> worker);
    // Этап 11: с именем воркера ACK, FAIL и RELEASE проверяют, что аренда
    // всё ещё его (LeaseLostError).
    Response ack(TaskId id, std::optional<WorkerName> worker);
    Response fail(TaskId id, std::optional<WorkerName> worker);
    Response release(TaskId id, std::optional<WorkerName> worker);
    Response status(TaskId id) const;
    Response type_of(TaskId id) const;
    Response bump(TaskId id, std::optional<std::int64_t> step);
    Response add_worker(WorkerName worker);
    Response gone(WorkerName worker);
    Response reap();
    Response list(QueueName queue, std::optional<MinPriority> min_priority, std::optional<Kind> kind,
                  std::optional<Limit> limit, std::optional<After> after) const;

    // Домашнее задание этапа 6.
    Response delay(TaskId id, std::chrono::seconds by);
    Response peek(QueueName queue) const;

    // Этап 9: когда задача поставлена — по системным часам (IClock::wall()).
    Response info(TaskId id) const;

    // Этап 12: метрики и конфигурация.
    Response stats() const;
    Response config(std::string_view action, std::optional<std::string_view> name,
                    std::optional<std::string_view> value);

    // Этап 11: PURGE — в фоне; PURGED — его итог. MOVE — перенос ожидающей
    // задачи в другую очередь, возможно другого шарда.
    Response purge(QueueName queue);
    Response purged(QueueName queue);
    Response move(TaskId id, QueueName queue);

    // Постановка одной задачи и пакета — один путь: SUBMIT — пакет из одной.
    [[nodiscard]] Response submit_all(const std::vector<Batch::Item>& items);

    // Задача по номеру: найти её шард, захватить его, fn(шард). Задача могла
    // уехать в другой шард (MOVE) между поиском и захватом — тогда поиск
    // повторяется. Нет задачи — UnknownTaskError.
    template <class F>
    Response with_task(TaskId id, F&& fn);
    template <class F>
    Response with_task(TaskId id, F&& fn) const;

    // Возврат аренды в очередь: Leased -> Pending. Общий для RELEASE, сборщика
    // и повтора после FAIL; reason — для события TaskReturned.
    void return_lease(Shard& shard, TaskId id, std::string_view reason);

    // Конец аренды — запись уходит и из leases, и из индекса по сроку. Не
    // бросает: удаление по ключу из двух деревьев.
    static void end_lease(Shard& shard, TaskId id) noexcept;

    // Аренда, которую команда с именем воркера вправе завершить.
    static void require_holder(const Shard& shard, TaskId id, const std::optional<WorkerName>& worker);

    // Возврат истёкших аренд и отложенных задач одного шарда.
    Reaped reap_shard(Shard& shard, Instant now);

    // Снять все ожидающие задачи очереди шарда — то, что делает поток PURGE
    // под замком шарда. Возвращает, сколько снято.
    std::size_t purge_queue(Shard& shard, std::string_view queue);

    // Запись перехода в журнал, если он ведётся. Вызывается под замком шарда
    // и только ставит строку в очередь журнала (AsyncLogSink).
    void record(TaskId id, std::string_view from, State to);

    // Этап 10: событие о переходе, который уже зафиксирован. Не бросает:
    // переход назад не откатить, и если на событие не хватило памяти или
    // издатель отказал, оно считается потерянным.
    //
    // Этап 11: публикуется сразу, под замком шарда. Комментарий этапа 10
    // обещал собирать события под замком, а публиковать после него, — но
    // тогда порядок событий одной задачи держался бы не на чем: POLL в одном
    // потоке отпустил замок, ACK в другом успел опубликовать TaskCompleted
    // раньше, чем первый — TaskLeased. Публикация под замком не ходит в сеть:
    // адаптер брокера кладёт событие в очередь своего клиента, а в сеть
    // ходит поток клиента (docs/concurrency.md).
    //
    // Этап 12: если запущен поток издателя — только в очередь уведомлений
    // (start_notifier). Очередь полна — событие потеряно, как и при отказе
    // издателя: команда не ждёт брокера.
    template <class Make>
    void raise(Make make) noexcept {
        if (!events_) {
            return;
        }
        try {
            DomainEvent event = make();
            if (notifying_) {
                if (!notices_.push(event)) {
                    ++lost_events_;
                    return;
                }
                // relaxed: pushed_ только считает; событие публикует сама
                // очередь (release в её push), а поток издателя будит семафор.
                pushed_.fetch_add(1, std::memory_order_relaxed);
                ready_.release();
                return;
            }
            const std::lock_guard lock(events_mutex_);
            events_->publish(event);
        } catch (...) {
            ++lost_events_;
        }
    }

    // Номера задач подряд: первый из count. Этап 12: атомарный счётчик
    // (разбор порядка памяти — в service.cpp).
    [[nodiscard]] TaskId reserve_ids(std::size_t count) noexcept;

    Shards shards_;
    TaskDirectory directory_;   // номер задачи -> шард, по полосам

    // Этап 12: срок аренды, предел тела и политика повторов — одна
    // неизменяемая версия на всех (CONFIG SET публикует новую). Команда
    // читает версию один раз и пользуется ею до конца.
    Published<RuntimeConfig> config_;
    Metrics metrics_;

    // Реестр воркеров владеет ими; аренды только наблюдают. Читают его
    // каждый POLL с именем, меняют WORKER и GONE — поэтому shared_mutex.
    mutable std::shared_mutex workers_mutex_;
    std::map<std::string, std::shared_ptr<Worker>, std::less<>> workers_;

    std::unique_ptr<ILogSink> log_;   // пусто — журнал не ведётся
    std::mutex journal_mutex_;
    std::unique_ptr<IEventPublisher> events_;   // пусто — события не публикуются
    std::mutex events_mutex_;
    std::atomic<std::size_t> lost_events_{0};
    const IClock* clock_;   // этап 9: часы — не во владении

    std::atomic<TaskId> next_id_{1};

    // Этап 12: очередь уведомлений и её поток. Поток объявлен раньше сборщика
    // и PURGE — значит, разрушается позже: они ещё могут поставить событие.
    static constexpr std::size_t notice_capacity = 65536;
    bool notifying_ = false;   // меняется только в start_notifier, до потоков
    MSQueue<DomainEvent> notices_{notice_capacity};
    std::counting_semaphore<> ready_{0};
    std::atomic<std::uint64_t> pushed_{0};
    std::atomic<std::uint64_t> delivered_{0};
    std::jthread notifier_;

    // Сборщик аренд.
    std::atomic<bool> reaping_{false};
    std::atomic<std::size_t> balked_{0};
    std::mutex reaper_mutex_;
    std::condition_variable_any reaper_wake_;
    std::jthread reaper_;

    // Фоновые PURGE: по потоку и итогу на очередь. Итог читает PURGED, а
    // future — тот, кто запускал (purge_async).
    struct PurgeState {
        bool running = true;
        std::size_t purged = 0;
        std::string error;   // непусто — очистка не удалась
    };
    std::mutex purge_mutex_;
    std::map<std::string, PurgeState, std::less<>> purges_;
    std::map<std::string, std::jthread, std::less<>> purgers_;
};

}  // namespace taskq
