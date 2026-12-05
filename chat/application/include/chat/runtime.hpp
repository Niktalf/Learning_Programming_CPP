#pragma once

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

#include "chat/published.hpp"

namespace chat {

// Этап 12: счётчики метрик для STATS.
//
// Почему relaxed. Счётчику нужна только неделимость его собственного
// изменения: fetch_add — одна операция чтения-изменения-записи при любом
// порядке памяти, и два потока, увеличившие счётчик одновременно, не потеряют
// ни одного увеличения. Чего от более строгих порядков нам не нужно — это
// синхронизации с другими данными: по значению счётчика никто не делает
// вывода, что видны какие-то другие записи. Счётчик ничего не публикует.
//
// Что теряем. Снимок из нескольких счётчиков не согласован: STATS, прочитавший
// delivered до доставки, а connections после выхода, покажет состояние,
// которого не было ни в один момент. Каждое значение верно само по себе.
struct Metrics {
    std::atomic<std::uint64_t> delivered{0};    // сообщений доставлено получателям
    std::atomic<std::int64_t> connections{0};   // активных сессий: вход +1, уход −1
    std::atomic<std::uint64_t> rooms{0};        // создано комнат
    std::atomic<std::uint64_t> timed_out{0};    // отключено сборщиком по таймауту

    [[nodiscard]] std::string to_string() const;
};

// Этап 12: конфигурация, которую меняет CONFIG SET и читают все потоки.
// Неизменяема после публикации (Published, published.hpp).
struct RuntimeConfig {
    std::size_t max_message = 0;   // max-message: предел длины текста /msg, байты; 0 — без предела
    std::chrono::seconds idle_timeout{0};   // idle-timeout: секунды; 0 — сборщик никого не отключает
    std::size_t max_rooms = 0;     // max-rooms: сколько комнат можно создать; 0 — без предела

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

}  // namespace chat
