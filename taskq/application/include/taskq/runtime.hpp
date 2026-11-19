#pragma once

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

#include "taskq/retry_policy.hpp"

namespace taskq {

// Этап 12: счётчики метрик для STATS.
//
// Почему relaxed. Счётчику нужна только неделимость его собственного
// изменения: fetch_add — одна операция чтения-изменения-записи при любом
// порядке памяти, и два потока, увеличившие счётчик одновременно, не потеряют
// ни одного увеличения. Чего от более строгих порядков нам не нужно — это
// синхронизации с другими данными: по значению счётчика никто не делает
// вывода, что видны какие-то другие записи. Счётчик ничего не публикует. Он
// не флаг готовности, не индекс в массив и не номер, по которому кто-то
// читает чужие данные.
//
// Что теряем. Снимок из нескольких счётчиков не согласован: STATS, прочитавший
// submitted раньше, а completed позже, может на миг показать completed больше
// submitted. Каждое значение верно само по себе.
struct Metrics {
    std::atomic<std::uint64_t> submitted{0};   // поставлено задач
    std::atomic<std::uint64_t> completed{0};   // ACK
    std::atomic<std::uint64_t> failed{0};      // FAIL без оставшихся попыток
    std::atomic<std::uint64_t> expired{0};     // возвращено сборщиком: аренда истекла или брошена
    // Активные воркеры — не счётчик событий, а текущее значение. Меняется
    // под мьютексом реестра воркеров (WORKER, GONE), а читается без него: для
    // чтения хватает relaxed по той же причине.
    std::atomic<std::int64_t> workers{0};

    static void add(std::atomic<std::uint64_t>& counter, std::uint64_t by = 1) noexcept {
        counter.fetch_add(by, std::memory_order_relaxed);
    }

    [[nodiscard]] std::string to_string() const;
};

// Этап 12: конфигурация, которую меняет CONFIG SET и читают все потоки.
// Неизменяема после публикации (Published, published.hpp).
struct RuntimeConfig {
    std::chrono::seconds lease_timeout{300};   // lease-timeout: срок аренды POLL, секунды
    std::size_t max_body = 0;                  // max-body: предел длины тела SUBMIT, байты; 0 — без предела
    RetryPolicy retry;                         // attempts: попыток на задачу; пауза — из --backoff

    // Ответ CONFIG GET.
    [[nodiscard]] std::string to_string() const;
};

// Изменить поле по имени из CONFIG SET. Пусто — изменено; иначе — причина
// отказа.
[[nodiscard]] std::optional<std::string> set_field(RuntimeConfig& config, std::string_view name,
                                                   std::string_view value);

}  // namespace taskq
