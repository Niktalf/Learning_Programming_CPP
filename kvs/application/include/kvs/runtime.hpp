#pragma once

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

#include "kvs/published.hpp"

namespace kvs {

// Этап 12: счётчики метрик для STATS.
//
// Почему relaxed. Счётчику нужна только атомарность самого инкремента: два
// потока, увеличившие его одновременно, не должны потерять ни одного
// увеличения (fetch_add — одна неделимая операция чтения-изменения-записи, при
// любом порядке памяти). Порядок относительно других переменных счётчику не
// нужен: по значению счётчика никто не судит, что видны какие-то другие
// данные, — он ничего не публикует и ни с чем не синхронизирует. Именно это и
// дают более строгие порядки, и именно это здесь не требуется.
//
// Что теряем. Снимок из нескольких счётчиков может оказаться несогласованным:
// STATS, прочитавший ops до инкремента, а hits после, покажет hits + misses
// больше ops. Для метрик это допустимо: каждое значение верно само по себе и
// в итоге сходится.
struct Metrics {
    std::atomic<std::uint64_t> ops{0};       // команды, дошедшие до сервера
    std::atomic<std::uint64_t> hits{0};      // GET нашёл ключ
    std::atomic<std::uint64_t> misses{0};    // GET не нашёл ключа
    std::atomic<std::uint64_t> expired{0};   // ключи, удалённые сборщиком по TTL

    void on_command() noexcept { ops.fetch_add(1, std::memory_order_relaxed); }
    void on_hit() noexcept { hits.fetch_add(1, std::memory_order_relaxed); }
    void on_miss() noexcept { misses.fetch_add(1, std::memory_order_relaxed); }
    void on_expired(std::uint64_t count) noexcept { expired.fetch_add(count, std::memory_order_relaxed); }

    [[nodiscard]] std::string to_string() const;
};

// Этап 12: конфигурация, которую меняет CONFIG SET и читают все потоки.
// Неизменяема после публикации (Published): поля меняются только построением
// новой версии.
struct RuntimeConfig {
    std::size_t max_value = 0;     // max-value: предел длины значения SET, байты; 0 — без предела
    std::size_t keys_limit = 100;  // keys-limit: сколько ключей KEYS отдаёт без явного предела
    std::chrono::milliseconds sweep_period{1000};   // sweep-ms: период сборщика TTL

    // Ответ CONFIG GET.
    [[nodiscard]] std::string to_string() const;
};

// Изменить поле по имени из CONFIG SET. Пусто — изменено; иначе — причина
// отказа.
[[nodiscard]] std::optional<std::string> set_field(RuntimeConfig& config, std::string_view name,
                                                   std::string_view value);

// То, что сервер даёт командам этапа 12: метрики и конфигурация.
struct Runtime {
    explicit Runtime(RuntimeConfig initial = RuntimeConfig()) : config(initial) {}

    Metrics metrics;
    Published<RuntimeConfig> config;
};

}  // namespace kvs
