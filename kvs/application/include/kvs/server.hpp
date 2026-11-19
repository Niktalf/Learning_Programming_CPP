#pragma once

#include <atomic>
#include <chrono>
#include <cstddef>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>

#include "kvs/call.hpp"
#include "kvs/commands.hpp"
#include "kvs/events.hpp"
#include "kvs/journal.hpp"
#include "kvs/request_cache.hpp"
#include "kvs/runtime.hpp"
#include "kvs/sharded_store.hpp"
#include "kvs/store.hpp"

namespace kvs {

// Сервер этапа 4: хранилище, кэш разобранных запросов и необязательный
// журнал. Владение однозначное: всё — поля, и всё освобождается
// деструктором Server в обратном порядке объявления; журнал с этапа 9 — по
// unique_ptr на порт, потому что его тип выбирает точка сборки.
//
// handle — единственная граница перехвата, как и на этапе 3: исключение
// любого вида превращается здесь в ответ клиенту. На этапе 15 handle будет
// вызывать сетевая сессия, на этапе 16 — обработчик HTTP-запроса.
//
// Этап 11: многопоточный сервер. Что под каким замком и почему — в
// docs/concurrency.md.
class Server final : private CommitHook, private AdminPort {
public:
    // Этап 9: все зависимости — снаружи. Хранилище приходит готовым (с
    // движком, пределом и часами), журнал — портами ILogSink и ILogSource
    // (journal.hpp). Сервер не знает ни файлов, ни путей, ни движков; собирает
    // его точка сборки make_server (compose.hpp). До этапа 9 конструктор
    // принимал Options с путём и сам открывал файл (docs/audit.md, запись 4).
    //
    // Если history задан, его записи сначала исполняются заново — так
    // хранилище восстанавливается после перезапуска; history нужен только
    // на время конструктора. Затем успешные изменения пишутся в log.
    //
    // Конструктор может бросить: запись не воспроизвелась. Деструктор Server
    // тогда не вызовется, но уже построенные поля разрушатся корректно.
    //
    // Этап 10: и издатель доменных событий — порт IEventPublisher
    // (events.hpp). Сервер забирает события хранилища после каждой команды и
    // публикует их; восстановленные из журнала записи событий не порождают —
    // они были опубликованы в прошлой жизни сервера.
    //
    // Этап 11: хранилище — набор шардов (ShardedStore), и handle можно
    // вызывать из многих потоков сразу. Второй конструктор — для тестов и
    // примеров прошлых этапов: одно хранилище становится единственным
    // шардом, то есть всё хранилище — под одним мьютексом.
    explicit Server(ShardedStore store, std::unique_ptr<ILogSink> log = nullptr,
                    const ILogSource* history = nullptr, std::unique_ptr<IEventPublisher> events = nullptr);
    explicit Server(Store store = Store(), std::unique_ptr<ILogSink> log = nullptr,
                    const ILogSource* history = nullptr, std::unique_ptr<IEventPublisher> events = nullptr)
        : Server(ShardedStore(std::move(store)), std::move(log), history, std::move(events)) {}

    // Этап 11: сервер держит мьютексы и потоки, и на него ссылаются они сами:
    // ни копировать, ни перемещать его нельзя. make_server отдаёт его по
    // unique_ptr.
    Server(const Server&) = delete;
    Server& operator=(const Server&) = delete;
    ~Server() override;

    // Потокобезопасно с этапа 11: сколько угодно потоков вызывают handle
    // одновременно — пул (thread_pool.hpp), нагрузочный тест, на этапе 15
    // сетевые сессии.
    [[nodiscard]] Response handle(std::string line);

    [[nodiscard]] const ShardedStore& store() const noexcept { return store_; }
    [[nodiscard]] const RequestCache& cache() const noexcept { return cache_; }

    // Сколько событий не удалось опубликовать: издатель бросил. Команда при
    // этом выполнена — события в KVS не важнее данных (docs/events.md).
    [[nodiscard]] std::size_t lost_events() const noexcept { return lost_events_.load(); }

    // --- Этап 11: сборка просроченных ключей ------------------------------

    // Один проход по всем шардам: удалить ключи с вышедшим сроком, записать
    // их в журнал как DEL, отдать события KeyExpired. Возвращает, сколько
    // удалено, — или пусто, если проход уже идёт в другом потоке.
    //
    // Домашнее задание этапа: Balking. Сборщик по таймеру, COMPACT и тест
    // могут попросить сборку одновременно. Второй запрос не ждёт первого
    // (Guarded Suspension заставил бы ждать) и не запускает второй проход
    // параллельно — он отказывается сразу. Ждать незачем: идущий проход и
    // так удалит всё, что успело истечь, а результат фоновой операции
    // вызывающему не нужен.
    std::optional<std::size_t> sweep();

    // Запустить фоновый сборщик: поток на std::jthread, проход раз в period.
    // Повторный вызов перезапускает сборщик с новым периодом.
    void start_sweeper(std::chrono::milliseconds period);

    // Этап 11: асинхронный результат. Внеочередной проход сборщика в
    // отдельном потоке; значение future — сколько удалено, пусто — проход
    // уже шёл. Пустой future (valid() == false) — уплотнение уже запущено и
    // не закончилось; второе не запускается.
    [[nodiscard]] std::future<std::optional<std::size_t>> compact();

    // Этап 12: метрики (STATS) и конфигурация (CONFIG).
    [[nodiscard]] Runtime& runtime() noexcept { return runtime_; }

private:
    ShardedStore store_;
    RequestCache cache_;
    std::unique_ptr<ILogSink> log_;   // пусто — журнал не ведётся
    std::unique_ptr<IEventPublisher> events_;   // этап 10: пусто — события не публикуются
    std::atomic<std::size_t> lost_events_{0};

    // Этап 11: журнал и издатель — по одному на сервер, а команды идут из
    // многих потоков. Каждый свой мьютекс берётся только под замком шарда и
    // только на время записи в очередь в памяти. Порядок захвата всегда
    // один — шард, потом журнал или издатель, — и обратного не бывает:
    // цикла ожидания нет.
    std::mutex journal_mutex_;
    std::mutex events_mutex_;

    std::atomic<bool> sweeping_{false};   // Balking: идёт ли проход сборщика

    Runtime runtime_;   // этап 12: метрики и конфигурация

    // Уплотнение по команде COMPACT: идёт ли оно и чем кончилось последнее
    // (внешний optional пуст — уплотнений ещё не было; внутренний — проход
    // уступил идущему сборщику).
    std::mutex compaction_mutex_;
    bool compacting_ = false;
    std::optional<std::optional<std::size_t>> last_compaction_;

    // Потоки — последними полями: разрушаются первыми, и к моменту, когда
    // исчезают хранилище и журнал, ни один из них уже не работает.
    std::jthread compactor_;
    std::jthread sweeper_;

    void committed(std::string_view record, std::span<Store* const> shards) override;
    bool start_compaction() override;
    [[nodiscard]] std::string compaction_status() override;

    // Отдать издателю события шарда. Вызывается под замком шарда.
    void publish_events(Store& shard) noexcept;
    void replay(const ILogSource* history);
};

}  // namespace kvs
