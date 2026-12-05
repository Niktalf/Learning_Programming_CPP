#pragma once

#include <condition_variable>
#include <cstddef>
#include <deque>
#include <functional>
#include <future>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

namespace kvs::bench {

// Пул этапа 11 — очередь std::deque под мьютексом, — для сравнения в
// bench_lockfree.cpp. Копия из истории коммитов (тег v11).

// Этап 11: пул потоков — фиксированное число рабочих потоков и общая очередь
// задач. Через него консольный клиент исполняет команды (app/main.cpp), а на
// этапе 15 его переиспользует модель «поток на клиента».
//
// Задача — что угодно вызываемое без аргументов; submit возвращает future её
// результата. Исключение задачи не роняет рабочий поток: packaged_task
// кладёт его в future, и вызывающий получит его из get().
//
// Завершение (shutdown, деструктор): новые задачи больше не принимаются
// (submit бросает PoolClosed), уже поставленные — дорабатываются до конца,
// и только потом потоки выходят. Задача, которую приняли, не теряется
// молча: её future всегда получит значение или исключение.
class MutexPool {
public:
    struct PoolClosed : std::runtime_error {
        PoolClosed() : std::runtime_error("thread pool is shut down") {}
    };

    // По умолчанию — столько потоков, сколько аппаратных: hardware_concurrency
    // вправе вернуть 0, если число неизвестно, и тогда поток один.
    explicit MutexPool(std::size_t threads = default_size()) {
        workers_.reserve(threads);
        for (std::size_t i = 0; i < threads; ++i) {
            workers_.emplace_back([this] { work(); });
        }
    }

    MutexPool(const MutexPool&) = delete;
    MutexPool& operator=(const MutexPool&) = delete;

    ~MutexPool() { shutdown(); }

    [[nodiscard]] static std::size_t default_size() noexcept {
        const unsigned found = std::thread::hardware_concurrency();
        return found == 0 ? 1 : found;
    }

    [[nodiscard]] std::size_t size() const noexcept { return workers_.size(); }

    template <class F>
    [[nodiscard]] std::future<std::invoke_result_t<std::decay_t<F>>> submit(F&& fn) {
        using Result = std::invoke_result_t<std::decay_t<F>>;
        std::packaged_task<Result()> task(std::forward<F>(fn));
        std::future<Result> result = task.get_future();
        {
            const std::lock_guard lock(mutex_);
            if (closed_) {
                throw PoolClosed();
            }
            // move_only_function, а не std::function: packaged_task нельзя
            // копировать, а std::function требует копируемости.
            queue_.emplace_back(std::move(task));
        }
        ready_.notify_one();   // будить после освобождения замка: проснувшийся сразу его получит
        return result;
    }

    // Закрыть очередь и дождаться, пока потоки доработают всё принятое.
    // Повторный вызов ничего не делает.
    void shutdown() {
        {
            const std::lock_guard lock(mutex_);
            closed_ = true;
        }
        ready_.notify_all();
        workers_.clear();   // jthread присоединяется в деструкторе
    }

private:
    // Рабочий поток. Выходит, только когда очередь закрыта и пуста: закрытие
    // не прерывает принятые задачи.
    void work() {
        while (true) {
            std::move_only_function<void()> task;
            {
                std::unique_lock lock(mutex_);
                ready_.wait(lock, [this] { return closed_ || !queue_.empty(); });
                if (queue_.empty()) {
                    return;   // закрыто и всё доделано
                }
                task = std::move(queue_.front());
                queue_.pop_front();
            }
            task();   // вне замка: задача не держит очередь
        }
    }

    std::mutex mutex_;
    std::condition_variable ready_;
    std::deque<std::move_only_function<void()>> queue_;
    bool closed_ = false;
    // Последним полем: потоки обращаются к очереди и разрушаются первыми.
    std::vector<std::jthread> workers_;
};

}  // namespace kvs::bench
