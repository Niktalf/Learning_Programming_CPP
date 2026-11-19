#pragma once

#include <atomic>
#include <cstddef>
#include <functional>
#include <future>
#include <optional>
#include <semaphore>
#include <stdexcept>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#include "kvs/lockfree.hpp"

namespace kvs {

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
//
// Этап 12: очередь — стек Трайбера без блокировок (LockFreeStack,
// lockfree.hpp) вместо deque под мьютексом. Ждать рабочим потокам по-прежнему
// нужно: семафор считает задачи в стеке, и пустой пул спит в ядре, а не
// крутится. Порядок выполнения — LIFO (почему это допустимо — lockfree.hpp).
// Сравнение с мьютексом — docs/benchmarks.md.

class ThreadPool {
public:
    struct PoolClosed : std::runtime_error {
        PoolClosed() : std::runtime_error("thread pool is shut down") {}
    };

    static constexpr std::size_t default_capacity = 4096;

    // По умолчанию — столько потоков, сколько аппаратных: hardware_concurrency
    // вправе вернуть 0, если число неизвестно, и тогда поток один.
    explicit ThreadPool(std::size_t threads = default_size(), std::size_t capacity = default_capacity)
        : queue_(capacity) {
        workers_.reserve(threads);
        for (std::size_t i = 0; i < threads; ++i) {
            workers_.emplace_back([this] { work(); });
        }
    }

    ThreadPool(const ThreadPool&) = delete;
    ThreadPool& operator=(const ThreadPool&) = delete;

    ~ThreadPool() { shutdown(); }

    [[nodiscard]] static std::size_t default_size() noexcept {
        const unsigned found = std::thread::hardware_concurrency();
        return found == 0 ? 1 : found;
    }

    [[nodiscard]] std::size_t size() const noexcept { return workers_.size(); }

    template <class F>
    [[nodiscard]] std::future<std::invoke_result_t<std::decay_t<F>>> submit(F&& fn) {
        using Result = std::invoke_result_t<std::decay_t<F>>;
        // Вход отмечается до проверки закрытия: shutdown дожидается, пока все
        // вошедшие выйдут, и только потом будит потоки на выход. Иначе задача,
        // прошедшая проверку за миг до закрытия, легла бы в стек, когда
        // потоки уже ушли, — и её future получил бы broken_promise.
        //
        // seq_cst у fetch_add и у load closed_ ниже — намеренно: это пара
        // «отметиться, затем проверить флаг» против «поднять флаг, затем
        // проверить отметки» в shutdown (схема Деккера). С release/acquire
        // оба потока могли бы прочитать старые значения: запись и следующее
        // за ней чтение другой переменной вправе переставиться, и только
        // единый порядок seq_cst это запрещает.
        entered_.fetch_add(1);
        struct Leave {
            std::atomic<std::size_t>& entered;
            ~Leave() { entered.fetch_sub(1); }
        } const leave{entered_};
        if (closed_.load()) {
            throw PoolClosed();
        }
        std::packaged_task<Result()> task(std::forward<F>(fn));
        std::future<Result> result = task.get_future();
        // move_only_function, а не std::function: packaged_task нельзя
        // копировать, а std::function требует копируемости.
        std::move_only_function<void()> job(std::move(task));
        // Стек полон — подождать, пока рабочие потоки разберут: ограниченная
        // ёмкость — цена арены без освобождения узлов.
        while (!queue_.push(job)) {
            std::this_thread::yield();
        }
        // Семафор — после стека: проснувшийся поток обязан найти задачу.
        available_.release();
        return result;
    }

    // Закрыть очередь и дождаться, пока потоки доработают всё принятое.
    // Повторный вызов ничего не делает.
    void shutdown() {
        if (closed_.exchange(true)) {
            workers_.clear();
            return;
        }
        // Дождаться submit, которые прошли проверку до закрытия.
        while (entered_.load() != 0) {
            std::this_thread::yield();
        }
        // По разрешению на выход каждому потоку: поток, получивший разрешение
        // и не нашедший задачи, выходит. Задач в стеке столько же, сколько
        // разрешений сверх этих, — поэтому каждая будет снята.
        available_.release(static_cast<std::ptrdiff_t>(workers_.size()));
        workers_.clear();   // jthread присоединяется в деструкторе
    }

private:
    void work() {
        while (true) {
            available_.acquire();
            if (std::optional<std::move_only_function<void()>> task = queue_.pop()) {
                (*task)();
                continue;
            }
            // Разрешение есть, задачи нет: это разрешение на выход.
            return;
        }
    }

    LockFreeStack<std::move_only_function<void()>> queue_;
    std::counting_semaphore<> available_{0};
    std::atomic<bool> closed_{false};
    std::atomic<std::size_t> entered_{0};
    // Последним полем: потоки обращаются к очереди и разрушаются первыми.
    std::vector<std::jthread> workers_;
};

}  // namespace kvs
