#pragma once

#include <atomic>
#include <chrono>
#include <cstddef>
#include <functional>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <semaphore>
#include <thread>
#include <utility>
#include <vector>

#include "chat/ms_queue.hpp"
#include "chat/runtime.hpp"
#include "chat/archive.hpp"
#include "chat/chat_store.hpp"
#include "chat/sharded_chat.hpp"
#include "chat/commands.hpp"
#include "chat/events.hpp"
#include "chat/journal.hpp"

namespace chat {

// Сервер этапа 4: хранилище с реестром пользователей и необязательный журнал
// сообщений. Всё — поля, и всё освобождается деструктором Server.
//
// handle — единственная граница перехвата, как и на этапе 3: исключение
// любого вида превращается здесь в ответ клиенту. На этапе 15 handle будет
// вызывать сетевая сессия, на этапе 16 — обработчик HTTP-запроса.
//
// Этап 11: многопоточный сервер. Что под каким замком и почему — в
// docs/concurrency.md.
class Server final : private CommitHook, private AdminPort {
public:
    // Этап 9: зависимости — снаружи. Хранилище приходит готовым (данные,
    // ёмкость истории, часы), журнал — портом ILogSink (journal.hpp). Сервер
    // не знает ни файлов, ни путей, ни движков; собирает его точка сборки
    // make_server (compose.hpp). До этапа 9 конструкторы принимали путь и
    // имя движка и сами открывали файл (docs/audit.md, запись 4).
    //
    // Журнал — архив отправленных сообщений, строка «комнаты<TAB>автор<TAB>
    // текст», как логи IRC-канала; история при перезапуске из него не
    // восстанавливается.
    //
    // Этап 10: и издатель доменных событий — порт IEventPublisher
    // (events.hpp). Сервер забирает события хранилища после каждой команды,
    // входа и выхода и публикует их.
    //
    // Этап 11: комнаты — в шардах, ники — в отдельном реестре
    // (sharded_chat.hpp), и handle можно вызывать из многих потоков сразу.
    // Первый конструктор — для тестов и примеров прошлых этапов: одно
    // хранилище — и единственный шард, и реестр, всё под одним мьютексом.
    explicit Server(ChatStore store = ChatStore(), std::unique_ptr<ILogSink> log = nullptr,
                    std::unique_ptr<IEventPublisher> events = nullptr, std::unique_ptr<IArchiveSink> archive = nullptr);
    Server(std::vector<ChatStore> shards, ChatStore registry, std::unique_ptr<ILogSink> log = nullptr,
           std::unique_ptr<IEventPublisher> events = nullptr, std::unique_ptr<IArchiveSink> archive = nullptr);

    // Этап 11: мьютексы и потоки — сервер не копируется и не перемещается;
    // make_server отдаёт его по unique_ptr.
    Server(const Server&) = delete;
    Server& operator=(const Server&) = delete;
    ~Server() override;

    // Вход и выход пользователя. Реестр владеет пользователем, пока тот в
    // чате; logout — это то, что на этапе 15 сделает отключение клиента.
    [[nodiscard]] Session login(std::string nick);
    void logout(const Session& session);

    // Каждая команда — и активность пользователя: сервер отмечает её до
    // разбора (этап 9, /whois). Потокобезопасно с этапа 11.
    [[nodiscard]] Response handle(Session& session, std::string line);

    [[nodiscard]] ShardedChat& chat() noexcept { return chat_; }
    [[nodiscard]] const ShardedChat& chat() const noexcept { return chat_; }

    // Сколько событий не удалось опубликовать: издатель бросил. Команда при
    // этом выполнена — сообщение в комнате есть (docs/events.md).
    [[nodiscard]] std::size_t lost_events() const noexcept { return lost_events_.load(); }

    // --- Этап 11: сборщик неактивных сессий -------------------------------

    // Один проход: отключить пользователей, бездействующих дольше timeout, —
    // убрать из комнат (UserLeft), из реестра и пометить отключёнными: их
    // сессии при следующей команде получат «unknown user». Возвращает,
    // скольких отключил, — или пусто, если проход уже идёт.
    //
    // Домашнее задание этапа: Balking. Сборщик по таймеру и тест могут
    // попросить сборку одновременно. Второй запрос не ждёт первого (Guarded
    // Suspension заставил бы ждать) и не запускает второй проход
    // параллельно — он отказывается сразу: идущий проход и так отключит
    // всех, кто успел заснуть, а результат фоновой операции вызывающему не
    // нужен.
    std::optional<std::size_t> sweep(std::chrono::steady_clock::duration timeout);

    // Фоновый сборщик: поток на std::jthread, проход раз в period.
    // Повторный вызов перезапускает сборщик.
    void start_sweeper(std::chrono::milliseconds period, std::chrono::steady_clock::duration timeout);

    // Сколько всего отключено по таймауту. Этап 12: это счётчик STATS.
    [[nodiscard]] std::size_t timed_out() const noexcept {
        return static_cast<std::size_t>(runtime_.metrics.timed_out.load(std::memory_order_relaxed));
    }

    // --- Этап 12: метрики, конфигурация, очередь исходящих ----------------

    [[nodiscard]] Runtime& runtime() noexcept { return runtime_; }

    // Дождаться, пока поток доставки разложит по входящим всё, что поставлено
    // в очередь исходящих до вызова. Для тестов и завершения.
    void wait_delivered() const noexcept;

    // Сколько строк не доставлено: очередь исходящих была полна.
    [[nodiscard]] std::size_t dropped_deliveries() const noexcept { return dropped_.load(); }

    // --- Этап 11: асинхронная выгрузка истории (/archive) -----------------

    // Снять копию истории комнаты (под замком её шарда) и записать её в
    // архив в отдельном потоке. future — куда записано; исключение — если
    // не удалось. Пустой future (valid() == false) — выгрузка этой комнаты
    // уже идёт, вторая не запускается. Бросает, если архив не настроен или
    // комнаты нет.
    [[nodiscard]] std::future<std::string> archive(std::string_view room);

private:
    ShardedChat chat_;
    std::unique_ptr<ILogSink> log_;   // пусто — журнал не ведётся
    std::unique_ptr<IEventPublisher> events_;   // этап 10: пусто — события не публикуются
    std::unique_ptr<IArchiveSink> archive_;     // этап 11: пусто — /archive недоступна
    std::atomic<std::size_t> lost_events_{0};

    Runtime runtime_;   // этап 12: метрики и конфигурация

    // Журнал и издатель — по одному, команды — из многих потоков. Каждый
    // мьютекс берётся только под замком шарда и только на запись в очередь
    // в памяти: шард → журнал или издатель, обратного нет.
    std::mutex journal_mutex_;
    std::mutex events_mutex_;

    std::atomic<bool> sweeping_{false};   // Balking: идёт ли проход сборщика

    // Выгрузки: какие идут и чем кончились последние. Поток — по одному на
    // комнату: следующая выгрузка той же комнаты заменяет поток предыдущей,
    // которая к тому времени закончилась.
    std::mutex archive_mutex_;
    std::set<std::string, std::less<>> archiving_;
    std::map<std::string, std::string, std::less<>> archived_;   // комната → итог для /archived
    std::map<std::string, std::jthread, std::less<>> archivers_;

    // Этап 12: очередь исходящих — много производителей (потоки команд,
    // рассылающие /msg), один потребитель (поток доставки). Строка — кому и
    // что. Получатель — weak_ptr: ушедший пользователь сообщение просто не
    // получит, очередь его не держит.
    struct Delivery {
        std::weak_ptr<User> to;
        std::string line;
    };
    static constexpr std::size_t outbox_capacity = 65536;
    MSQueue<Delivery> outbox_{outbox_capacity};
    std::counting_semaphore<> outbox_ready_{0};
    std::atomic<std::uint64_t> queued_{0};
    std::atomic<std::uint64_t> handed_{0};
    std::atomic<std::size_t> dropped_{0};
    std::jthread delivery_;

    // Поток сборщика — последним полем: разрушается первым.
    std::jthread sweeper_;

    void publish(std::span<ChatStore* const> shards) override;
    void journal(std::string_view record) override;
    void deliver(const std::vector<std::shared_ptr<User>>& recipients, const std::string& line) override;
    void start_delivery();
    bool start_archive(std::string_view room) override;
    [[nodiscard]] std::string archive_status(std::string_view room) override;

    // Убрать пользователя из всех комнат и из реестра. Общая часть выхода и
    // сборщика.
    void disconnect(const std::shared_ptr<User>& user);
    void publish_events(ChatStore& shard) noexcept;
};

}  // namespace chat
