#include "kvs/server.hpp"

#include <array>
#include <chrono>
#include <condition_variable>
#include <exception>
#include <format>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <utility>
#include <vector>

#include "kvs/commands.hpp"
#include "kvs/errors.hpp"
#include "kvs/reply.hpp"

namespace kvs {

namespace {

// Запись журнала для ключа, удалённого сборщиком: DEL так, чтобы лексер
// прочитал ключ обратно. Ключ с пробелом мог прийти только в кавычках —
// кавычек внутри него, значит, нет, и кавычки снаружи его не исказят.
[[nodiscard]] std::string del_record(std::string_view key) {
    const bool quote = key.empty() || key.find(' ') != std::string_view::npos;
    return quote ? std::format("DEL \"{}\"", key) : std::format("DEL {}", key);
}

}  // namespace

Server::Server(ShardedStore store, std::unique_ptr<ILogSink> log, const ILogSource* history,
               std::unique_ptr<IEventPublisher> events)
    : store_(std::move(store)), log_(std::move(log)), events_(std::move(events)) {
    // Восстановление идёт без записи событий; включается она после него.
    // Потоков ещё нет: сервер виден только этому конструктору.
    store_.record_events(false);
    replay(history);
    store_.record_events(events_ != nullptr);
}

// Явный деструктор — ради порядка: сначала остановить потоки, потом
// разрушать остальное. Поля потоков объявлены последними и так разрушились
// бы первыми; здесь это сказано ещё и словами — и сборщик, и уплотнение
// просыпаются по запросу остановки немедленно, а не по таймауту.
Server::~Server() {
    sweeper_ = std::jthread();
    compactor_ = std::jthread();
}

void Server::replay(const ILogSource* history) {
    if (history == nullptr) {
        return;
    }
    const std::vector<std::string> records = history->records();
    for (std::size_t i = 0; i < records.size(); ++i) {
        // Восстановление — не граница: неудача здесь означает испорченный
        // журнал, и сервер запускаться не должен. Контекст прикладывается тем
        // же std::throw_with_nested, что и при исполнении команды.
        try {
            static_cast<void>(execute(store_, records[i]));
        } catch (...) {
            std::throw_with_nested(KvError("while replaying " + history->name() + " line " +
                                           std::to_string(i + 1)));
        }
    }
}

Response Server::handle(std::string line) {
    runtime_.metrics.on_command();   // этап 12: и неудачные команды — тоже операции
    try {
        // Владелец запроса — эта функция, пока команда исполняется. Кэш
        // только наблюдает через weak_ptr.
        const std::shared_ptr<const Request> request = cache_.get(line);
        // Этап 11: команда получает шарды и крючок фиксации. Журнал и
        // события теперь не здесь, после команды, а в committed — под замком
        // шарда, пока порядок изменений ещё определён.
        Call call(store_, request->text(), request->command().writes(), this, this, &runtime_);
        return request->command()(call);
    } catch (...) {
        // catch (...) допустим только здесь, на самой внешней границе, и
        // только с осмысленным ответом. Проглотить молча было бы хуже, чем
        // упасть. Формат ответа — дело Reply (этап 9).
        return Reply::error(std::current_exception());
    }
}

// Под замком шарда (или нескольких — MSET). Только запись в очередь журнала
// и в очередь издателя: обе в памяти. Файл пишет поток AsyncLogSink, в сеть
// ходит поток клиента брокера — ни один из них ни одного нашего замка не
// держит (docs/concurrency.md).
//
// В журнал — только успешные изменения: неудачная команда сюда не
// доходит, её исключение вышло из обработчика раньше.
//
// Ограничение, о котором стоит знать: если запись в журнал не удалась,
// хранилище уже изменено, а клиент получит ошибку. Журнал до исполнения
// (write-ahead) этого не допускает, но требует отката по журналу. К этому
// вопросу курс вернётся на этапе 17, вместе со снапшотами.
void Server::committed(std::string_view record, std::span<Store* const> shards) {
    try {
        if (log_) {
            const std::lock_guard lock(journal_mutex_);
            log_->append(record);
        }
    } catch (...) {
        // Изменение уже произошло — и событие о нём уходит, даже если журнал
        // бросил.
        for (Store* const shard : shards) {
            publish_events(*shard);
        }
        throw;
    }
    for (Store* const shard : shards) {
        publish_events(*shard);
    }
}

void Server::publish_events(Store& shard) noexcept {
    if (!events_) {
        return;
    }
    const std::lock_guard lock(events_mutex_);
    for (const DomainEvent& event : shard.take_events()) {
        try {
            events_->publish(event);
        } catch (...) {
            // Решение этапа 10 (docs/events.md, домашнее задание): событие
            // теряется, команда остаётся выполненной. Ни блокировать
            // хранилище из-за брокера, ни отказывать клиенту в записи,
            // которая уже сделана, сервер не будет.
            lost_events_.fetch_add(1);
        }
    }
}

// --- Этап 11: сборка просроченных ключей ---------------------------------

std::optional<std::size_t> Server::sweep() {
    // Balking: exchange атомарно ставит флаг и возвращает прежнее значение.
    // Прежнее true — проход уже идёт, и этот вызов отказывается, ни на чём не
    // блокируясь. Проверить флаг и потом поставить его двумя операциями было
    // бы гонкой: два потока прочли бы false оба.
    if (sweeping_.exchange(true)) {
        return std::nullopt;
    }
    // Снять флаг на любом выходе, в том числе по исключению.
    struct Reset {
        std::atomic<bool>& flag;
        ~Reset() { flag.store(false); }
    } const reset{sweeping_};

    std::size_t removed = 0;
    // Шарды по одному: пока сборщик чистит шард 3, остальные пятнадцать
    // работают как обычно.
    store_.for_each_shard([&](std::size_t, Store& shard) {
        const std::vector<std::string> keys = shard.collect_expired();
        removed += keys.size();
        runtime_.metrics.on_expired(keys.size());   // этап 12: вытеснения по TTL
        for (const std::string& key : keys) {
            const std::array<Store*, 1> one{&shard};
            committed(del_record(key), one);
        }
    });
    return removed;
}

void Server::start_sweeper(std::chrono::milliseconds period) {
    // Этап 12: период — поле конфигурации (CONFIG SET sweep-ms). Сборщик
    // читает его в начале каждого ожидания, так что новое значение действует
    // со следующего прохода.
    runtime_.config.update([period](RuntimeConfig& next) {
        next.sweep_period = period;
        return true;
    });
    // Присваивание jthread останавливает и дожидается прежнего сборщика.
    sweeper_ = std::jthread([this](std::stop_token stop) {
        // Сборщик спит на условной переменной до таймаута или до запроса
        // остановки — что раньше. Мьютекс и переменная — свои, локальные:
        // будить сборщика, кроме остановки, некому.
        //
        // condition_variable_any::wait_for с stop_token — C++20: запрос
        // остановки будит ожидание сразу. С sleep_for и флагом остановка
        // ждала бы конца сна — до period; на этапе 15 это задержка при
        // каждом завершении сервера.
        std::mutex mutex;
        std::condition_variable_any wake;
        std::unique_lock lock(mutex);
        while (!stop.stop_requested()) {
            // Предикат — только «просили остановиться»: других причин
            // проснуться раньше нет, а ложные пробуждения он отсеивает.
            const std::chrono::milliseconds current = runtime_.config.get().sweep_period;
            if (wake.wait_for(lock, stop, current, [&stop] { return stop.stop_requested(); })) {
                break;
            }
            lock.unlock();   // сборка идёт без этого мьютекса
            static_cast<void>(sweep());
            lock.lock();
        }
    });
}

// Асинхронный результат через std::promise: поток уплотнения кладёт в него
// значение, вызывающий получает future сразу.
//
// Почему не std::async(f) с политикой по умолчанию. Политика по умолчанию —
// async | deferred, и реализация вправе выбрать deferred: тогда f
// выполнится синхронно в том потоке, который позовёт get(), — то есть
// никогда, если результат не спросят. Асинхронность была бы мнимой, и
// какой она окажется, решала бы стандартная библиотека. Вдобавок деструктор
// future, полученного от std::async, ждёт окончания работы: забытый future
// превращает «запустить в фоне» в «выполнить прямо здесь».
std::future<std::optional<std::size_t>> Server::compact() {
    const std::lock_guard lock(compaction_mutex_);
    if (compacting_) {
        return {};   // уже идёт — второе не запускается (Balking)
    }
    compacting_ = true;
    std::promise<std::optional<std::size_t>> promise;
    std::future<std::optional<std::size_t>> result = promise.get_future();
    // Прежний поток уплотнения закончил работу (compacting_ было false), и
    // присваивание просто дожидается его выхода.
    compactor_ = std::jthread([this, promise = std::move(promise)]() mutable {
        try {
            const std::optional<std::size_t> removed = sweep();
            {
                const std::lock_guard done(compaction_mutex_);
                last_compaction_ = removed;
                compacting_ = false;
            }
            promise.set_value(removed);
        } catch (...) {
            {
                const std::lock_guard done(compaction_mutex_);
                compacting_ = false;
            }
            promise.set_exception(std::current_exception());
        }
    });
    return result;
}

bool Server::start_compaction() {
    return compact().valid();
}

std::string Server::compaction_status() {
    const std::lock_guard lock(compaction_mutex_);
    if (compacting_) {
        return "compaction running";
    }
    if (!last_compaction_) {
        return "no compaction yet";
    }
    if (!*last_compaction_) {
        return "last compaction skipped: collector was running";
    }
    return std::format("last compaction removed {} keys", **last_compaction_);
}

}  // namespace kvs
