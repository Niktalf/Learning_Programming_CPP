#pragma once

#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>

#include "chat/journal.hpp"

namespace chat {

// Этап 11: журнал, который пишет в файл в своём потоке.
//
// Шаблон — Active Object (POSA2): у объекта свой поток, а вызов его метода —
// это не исполнение, а сообщение в очередь. append кладёт запись в очередь и
// сразу возвращается; поток журнала забирает записи и пишет их во
// вложенный журнал (файл) — без чьих-либо замков, кроме собственного
// замка очереди, да и тот на время записи отпущен.
//
// Решает: Server вызывает append под замком шарда — только так порядок
// сообщений одной комнаты в журнале совпадает с порядком в её истории
// (commands.hpp, CommitHook). Запись в файл под замком шарда остановила бы
// все команды этого шарда на время ввода-вывода. С Active Object под
// замком — только вставка строки в очередь в памяти.
//
// Платит:
//   - ответ OK уходит клиенту раньше, чем запись легла в файл. Упади
//     процесс между ними — последние записи пропадут. Так же устроен Redis с
//     appendfsync everysec; гарантия «записано до ответа» стоила бы файла
//     под замком;
//   - ошибку записи уже некому вернуть: клиент получил OK. Ошибки
//     считаются (failures) и печатаются в stderr;
//   - очередь не ограничена: если диск медленнее потока команд, она растёт.
//     Граница с отказом в записи — тема этапа 17 (обратное давление).
class AsyncLogSink final : public ILogSink {
public:
    explicit AsyncLogSink(std::unique_ptr<ILogSink> inner);
    AsyncLogSink(const AsyncLogSink&) = delete;
    AsyncLogSink& operator=(const AsyncLogSink&) = delete;

    // Дописывает всё, что успели поставить, и только потом останавливает
    // поток: записи, на которые клиент уже получил OK, не теряются при
    // штатной остановке.
    ~AsyncLogSink() override;

    void append(std::string_view record) override;

    // Дождаться, пока всё поставленное до этого вызова ляжет во вложенный
    // журнал. Для тестов и для остановки.
    void flush();

    [[nodiscard]] std::uint64_t failures() const;

private:
    void run(std::stop_token stop);

    std::unique_ptr<ILogSink> inner_;
    mutable std::mutex mutex_;
    std::condition_variable_any wake_;   // поток журнала: есть работа или пора выходить
    std::condition_variable written_;    // flush: записи дошли
    std::deque<std::string> queue_;
    std::uint64_t queued_ = 0;    // сколько записей поставлено за всё время
    std::uint64_t written_count_ = 0;   // сколько из них дошло до вложенного журнала
    std::uint64_t failures_ = 0;
    std::jthread worker_;   // последним: разрушается первым
};

}  // namespace chat
