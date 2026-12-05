#include "taskq/async_log.hpp"

#include <deque>
#include <exception>
#include <memory>
#include <mutex>
#include <print>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>

namespace taskq {

AsyncLogSink::AsyncLogSink(std::unique_ptr<ILogSink> inner)
    : inner_(std::move(inner)), worker_([this](std::stop_token stop) { run(stop); }) {}

AsyncLogSink::~AsyncLogSink() {
    // Запрос остановки будит поток; поток выходит, только опустошив
    // очередь (run). Присоединение — в деструкторе jthread.
    worker_.request_stop();
}

void AsyncLogSink::append(std::string_view record) {
    {
        const std::lock_guard lock(mutex_);
        queue_.emplace_back(record);
        ++queued_;
    }
    wake_.notify_one();
}

void AsyncLogSink::flush() {
    std::unique_lock lock(mutex_);
    const std::uint64_t target = queued_;
    written_.wait(lock, [&] { return written_count_ >= target; });
}

std::uint64_t AsyncLogSink::failures() const {
    const std::lock_guard lock(mutex_);
    return failures_;
}

void AsyncLogSink::run(std::stop_token stop) {
    std::unique_lock lock(mutex_);
    while (true) {
        // Ждать работу или остановку. wait с stop_token возвращает false,
        // если проснулся по остановке, а предикат ложен, — тогда очередь
        // пуста и можно выходить.
        wake_.wait(lock, stop, [this] { return !queue_.empty(); });
        if (queue_.empty()) {
            return;   // остановка, и всё уже записано
        }
        // Забрать всё разом и писать без замка: append из других потоков
        // тем временем кладёт новые записи в пустую очередь.
        std::deque<std::string> batch;
        batch.swap(queue_);
        lock.unlock();
        std::uint64_t failed = 0;
        for (const std::string& record : batch) {
            try {
                inner_->append(record);
            } catch (const std::exception& e) {
                ++failed;
                std::println(stderr, "[journal] write failed: {}", e.what());
            }
        }
        lock.lock();
        written_count_ += batch.size();
        failures_ += failed;
        written_.notify_all();
    }
}

}  // namespace taskq
