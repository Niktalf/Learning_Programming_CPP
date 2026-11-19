#pragma once

#include <sys/wait.h>
#include <unistd.h>

#include <chrono>
#include <csignal>
#include <cstdlib>
#include <functional>
#include <thread>

namespace taskq::testing {

// Этап 11: исполнить сценарий в дочернем процессе и узнать, чем он кончился.
//
// Зачем процесс. Тест на взаимную блокировку обязан действительно зависнуть,
// а два потока, ждущих друг друга на std::mutex, не прервать ничем: у
// мьютекса нет ни таймаута, ни отмены. Зависни они в процессе теста —
// повис бы весь ctest. В дочернем процессе их можно просто убить: процесс
// ждёт родитель, и если тот не дождался выхода за отведённое время,
// сценарий признан зависшим, а процесс получает SIGKILL.
//
// fork делается до того, как тест запустил свои потоки: в дочернем
// процессе после fork живёт только вызвавший поток, и сценарий начинает
// с чистого листа.
enum class Outcome { Finished, Failed, Hung };

[[nodiscard]] inline Outcome run_in_child(const std::function<bool()>& scenario,
                                          std::chrono::milliseconds patience) {
    const pid_t child = ::fork();
    if (child == 0) {
        // В дочернем процессе — только сценарий и немедленный выход:
        // _exit не вызывает ни деструкторов статических объектов, ни
        // обработчиков atexit, которые достались от родителя.
        ::_exit(scenario() ? 0 : 1);
    }
    const auto deadline = std::chrono::steady_clock::now() + patience;
    int status = 0;
    while (std::chrono::steady_clock::now() < deadline) {
        if (::waitpid(child, &status, WNOHANG) == child) {
            return WIFEXITED(status) && WEXITSTATUS(status) == 0 ? Outcome::Finished : Outcome::Failed;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    ::kill(child, SIGKILL);
    ::waitpid(child, &status, 0);
    return Outcome::Hung;
}

}  // namespace taskq::testing
