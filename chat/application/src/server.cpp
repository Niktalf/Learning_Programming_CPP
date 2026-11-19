#include "chat/server.hpp"

#include <array>
#include <condition_variable>
#include <exception>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <utility>
#include <vector>

#include "chat/commands.hpp"
#include "chat/errors.hpp"
#include "chat/input_line.hpp"
#include "chat/reply.hpp"

namespace chat {

Server::Server(ChatStore store, std::unique_ptr<ILogSink> log, std::unique_ptr<IEventPublisher> events,
               std::unique_ptr<IArchiveSink> archive)
    : chat_(std::move(store)), log_(std::move(log)), events_(std::move(events)), archive_(std::move(archive)) {
    // Потоков ещё нет: сервер виден только этому конструктору.
    chat_.record_events(events_ != nullptr);
    start_delivery();
}

Server::Server(std::vector<ChatStore> shards, ChatStore registry, std::unique_ptr<ILogSink> log,
               std::unique_ptr<IEventPublisher> events, std::unique_ptr<IArchiveSink> archive)
    : chat_(std::move(shards), std::move(registry)), log_(std::move(log)), events_(std::move(events)),
      archive_(std::move(archive)) {
    chat_.record_events(events_ != nullptr);
    start_delivery();
}

// Сначала остановить потоки — сборщик и выгрузки, — потом разрушать
// остальное. Сборщик просыпается по запросу остановки сразу, выгрузки
// дописывают свой файл.
Server::~Server() {
    sweeper_ = std::jthread();
    // Потоки выгрузок забираются под замком, а присоединяются — без него:
    // последним действием выгрузка берёт archive_mutex_, и ждать её под ним
    // значило бы ждать вечно.
    std::map<std::string, std::jthread, std::less<>> finishing;
    {
        const std::lock_guard lock(archive_mutex_);
        finishing.swap(archivers_);
    }
    finishing.clear();
    // Этап 12: последним — поток доставки. Ставить в очередь больше некому;
    // он раскладывает оставшееся и выходит.
    delivery_.request_stop();
    outbox_ready_.release();
    delivery_.join();
}

// Этап 12: поток доставки — единственный потребитель очереди исходящих.
void Server::start_delivery() {
    delivery_ = std::jthread([this](std::stop_token stop) {
        while (true) {
            // Разрешение семафора — одно на поставленную строку и одно на
            // выход. Строку кладут в очередь до release, так что за
            // разрешением строки она в очереди уже есть.
            outbox_ready_.acquire();
            if (std::optional<Delivery> item = outbox_.pop()) {
                if (const std::shared_ptr<User> user = item->to.lock(); user && user->connected()) {
                    try {
                        user->deliver(std::move(item->line));
                        runtime_.metrics.delivered.fetch_add(1, std::memory_order_relaxed);
                    } catch (...) {
                        ++dropped_;   // памяти не хватило на строку во входящих
                    }
                }
                // release: wait_delivered, увидевший новое значение, видит и
                // входящие, в которые строку положили.
                handed_.fetch_add(1, std::memory_order_release);
                continue;
            }
            if (stop.stop_requested()) {
                return;   // разрешение на выход, и очередь пуста
            }
        }
    });
}

// Под замком шарда комнаты: только постановка в очередь без блокировок, ни
// одного ожидания. Очередь полна — строка теряется, отправитель об этом не
// узнаёт: сообщение уже в истории комнаты, и получатель увидит его в /history.
void Server::deliver(const std::vector<std::shared_ptr<User>>& recipients, const std::string& line) {
    for (const std::shared_ptr<User>& user : recipients) {
        Delivery item{user, line};
        if (!outbox_.push(item)) {
            ++dropped_;
            continue;
        }
        // relaxed: queued_ только считает; строку публикует сама очередь
        // (release в её push).
        queued_.fetch_add(1, std::memory_order_relaxed);
        outbox_ready_.release();
    }
}

void Server::wait_delivered() const noexcept {
    const std::uint64_t target = queued_.load(std::memory_order_relaxed);
    while (handed_.load(std::memory_order_acquire) < target) {
        std::this_thread::yield();
    }
}

Session Server::login(std::string nick) {
    // Занятый ник — NicknameTakenError. Сессия получает пользователя сразу:
    // дальше реестр ей не нужен (sharded_chat.hpp).
    std::shared_ptr<User> user = chat_.with_registry([&](ChatStore& registry) { return registry.register_user(nick); });
    // Этап 12: relaxed — счётчик ничего не публикует (runtime.hpp).
    runtime_.metrics.connections.fetch_add(1, std::memory_order_relaxed);
    return Session{std::move(nick), std::move(user)};
}

void Server::logout(const Session& session) {
    std::shared_ptr<User> user = session.user ? session.user : chat_.find_user(session.nick);
    if (user && user->connected()) {
        disconnect(user);
    }
}

// Сначала комнаты, потом реестр. В обратном порядке, пока пользователь
// ещё в комнатах, но уже не в реестре, /who показал бы его, а /whois — нет.
// И только так нет двойных событий, когда реестр и шард — одно хранилище:
// release_user выдаёт UserLeft за комнаты, где пользователь ещё числится, а
// после depart он не числится нигде.
void Server::disconnect(const std::shared_ptr<User>& user) {
    // Этап 12: снять флаг и узнать, кто снял его первым, — одна операция.
    // Выход и сборщик могут отключать одного пользователя одновременно;
    // второй уходит здесь, и счётчик соединений не уменьшится дважды.
    if (!user->disconnect()) {
        return;
    }
    runtime_.metrics.connections.fetch_sub(1, std::memory_order_relaxed);
    chat_.for_each_shard([&](std::size_t, ChatStore& shard) {
        shard.depart(user);
        publish_events(shard);
    });
    const std::string nick = user->nick();
    chat_.with_registry([&](ChatStore& registry) {
        registry.release_user(nick);
        publish_events(registry);
    });
}

Response Server::handle(Session& session, std::string line) {
    const InputLine input{std::move(line)};
    // Отметка активности: сессия держит пользователя, и реестр для этого не
    // нужен; отметка — atomic у самого пользователя.
    if (const std::shared_ptr<User> user = session.user ? session.user : chat_.find_user(session.nick)) {
        user->touch(chat_.clock().now());
    }
    try {
        // Этап 11: команда получает шарды и крючок фиксации. Журнал и
        // события — в publish и journal, под замком шарда, пока порядок
        // сообщений ещё определён.
        Context call(chat_, session, this, this, &runtime_);
        return commands().bind(input.view())(call);
    } catch (...) {
        // catch (...) допустим только здесь, на самой внешней границе, и
        // только с осмысленным ответом. Формат ответа — дело Reply (этап 9).
        return Reply::error(std::current_exception());
    }
}

// Под замком шарда: только очереди в памяти. Файл журнала пишет поток
// AsyncLogSink, в сеть ходит поток клиента брокера — ни один из них ни
// одного нашего замка не держит (docs/concurrency.md).
void Server::journal(std::string_view record) {
    if (log_) {
        const std::lock_guard lock(journal_mutex_);
        log_->append(record);
    }
}

void Server::publish(std::span<ChatStore* const> shards) {
    for (ChatStore* const shard : shards) {
        publish_events(*shard);
    }
}

void Server::publish_events(ChatStore& shard) noexcept {
    if (!events_ || !shard.has_events()) {
        return;
    }
    const std::lock_guard lock(events_mutex_);
    for (const DomainEvent& event : shard.take_events()) {
        try {
            events_->publish(event);
        } catch (...) {
            // Решение этапа 10 (docs/events.md, домашнее задание): событие
            // теряется, команда остаётся выполненной. Сообщение уже в
            // комнате, и отказывать отправителю из-за брокера сервер не
            // будет.
            lost_events_.fetch_add(1);
        }
    }
}

// --- Этап 11: сборщик неактивных сессий -----------------------------------

std::optional<std::size_t> Server::sweep(std::chrono::steady_clock::duration timeout) {
    // Balking: exchange атомарно ставит флаг и возвращает прежнее значение.
    // Прежнее true — проход уже идёт, и этот вызов отказывается, ни на чём
    // не блокируясь. Проверить флаг и потом поставить двумя операциями было
    // бы гонкой: оба потока прочли бы false.
    if (sweeping_.exchange(true)) {
        return std::nullopt;
    }
    struct Reset {
        std::atomic<bool>& flag;
        ~Reset() { flag.store(false); }
    } const reset{sweeping_};

    // Кого отключать — решает реестр под своим мьютексом; отключение —
    // по одному, шард за шардом, без вложенных захватов.
    const std::vector<std::shared_ptr<User>> idle =
        chat_.with_registry([&](ChatStore& registry) { return registry.idle_longer_than(timeout); });
    std::size_t dropped = 0;
    for (const std::shared_ptr<User>& user : idle) {
        // Между списком и отключением пользователь мог выйти сам или
        // проявиться: тогда его не трогаем.
        if (user->connected() && chat_.clock().now() - user->last_active() > timeout) {
            disconnect(user);
            ++dropped;
        }
    }
    runtime_.metrics.timed_out.fetch_add(dropped, std::memory_order_relaxed);
    return dropped;
}

void Server::start_sweeper(std::chrono::milliseconds period, std::chrono::steady_clock::duration timeout) {
    // Этап 12: таймаут — поле конфигурации (/config set idle-timeout N).
    // Сборщик читает его в начале каждого прохода: новое значение действует
    // со следующего, 0 — проход никого не отключает.
    const auto seconds = std::chrono::ceil<std::chrono::seconds>(timeout);
    runtime_.config.update([seconds](RuntimeConfig& next) {
        next.idle_timeout = seconds;
        return true;
    });
    // Присваивание jthread останавливает и дожидается прежнего сборщика.
    sweeper_ = std::jthread([this, period](std::stop_token stop) {
        // Спит на условной переменной до таймаута или до запроса остановки —
        // что раньше. condition_variable_any::wait_for со stop_token (C++20)
        // будит ожидание по остановке сразу; со sleep_for и флагом остановка
        // ждала бы конца периода.
        std::mutex mutex;
        std::condition_variable_any wake;
        std::unique_lock lock(mutex);
        while (!stop.stop_requested()) {
            if (wake.wait_for(lock, stop, period, [&stop] { return stop.stop_requested(); })) {
                break;
            }
            lock.unlock();   // сборка идёт без этого мьютекса
            if (const std::chrono::seconds idle = runtime_.config.get().idle_timeout; idle.count() != 0) {
                static_cast<void>(sweep(idle));
            }
            lock.lock();
        }
    });
}

// --- Этап 11: выгрузка истории ---------------------------------------------

// Асинхронный результат через std::promise: поток выгрузки кладёт в него
// путь к файлу, вызывающий получает future сразу.
//
// Почему не std::async(f) с политикой по умолчанию. Политика по умолчанию —
// async | deferred, и реализация вправе выбрать deferred: тогда выгрузка
// выполнится синхронно в том потоке, который позовёт get(), — то есть
// никогда, если результат не спросят. Асинхронность была бы мнимой, и
// какой она окажется, решала бы стандартная библиотека. Вдобавок
// деструктор future от std::async ждёт окончания работы: забытый future
// превращает «выгрузить в фоне» в «выгрузить прямо здесь».
std::future<std::string> Server::archive(std::string_view room) {
    if (!archive_) {
        throw ChatError("archive is not configured (start with --archive=DIR)");
    }
    // Копия истории — строки, собранные под замком шарда, и только копия:
    // файл пишется потом, в другом потоке, без замков чата. Именно строки,
    // а не Entry: Entry — ссылка в кольцевой буфер, и после замка её слот
    // может занять другое сообщение.
    std::vector<std::string> lines = chat_.with_room_shared(room, [&](const ChatStore& shard) {
        const auto entries =
            shard.history_where(room, [](const MessagePtr&) { return true; }, shard.history_capacity());
        if (!entries) {
            throw UnknownRoomError(std::string(room));
        }
        std::vector<std::string> copy;
        copy.reserve(entries->size());
        for (const ChatStore::Entry& entry : *entries) {
            copy.push_back(Reply::message_line(entry, true));
        }
        return copy;
    });

    const std::lock_guard lock(archive_mutex_);
    if (archiving_.contains(room)) {
        return {};   // эта комната уже выгружается
    }
    archiving_.emplace(room);
    std::promise<std::string> promise;
    std::future<std::string> result = promise.get_future();
    // Присваивание дожидается прежнего потока этой комнаты. Он закончил:
    // комнаты нет в archiving_, а убирает её он сам последним действием под
    // этим мьютексом, — так что ждать здесь нечего, и замок не держит его.
    archivers_[std::string(room)] = std::jthread([this, name = std::string(room), lines = std::move(lines),
                                                  promise = std::move(promise)]() mutable {
        std::string outcome;
        try {
            std::string path = archive_->write(name, lines);
            outcome = "archived to " + path;
            promise.set_value(std::move(path));
        } catch (const std::exception& e) {
            outcome = std::string("archive failed: ") + e.what();
            promise.set_exception(std::current_exception());
        }
        const std::lock_guard done(archive_mutex_);
        archiving_.erase(name);
        archived_.insert_or_assign(name, std::move(outcome));
    });
    return result;
}

bool Server::start_archive(std::string_view room) {
    return archive(room).valid();
}

std::string Server::archive_status(std::string_view room) {
    const std::lock_guard lock(archive_mutex_);
    if (archiving_.contains(room)) {
        return "archive running";
    }
    const auto it = archived_.find(room);
    return it == archived_.end() ? "no archive yet" : it->second;
}

}  // namespace chat
