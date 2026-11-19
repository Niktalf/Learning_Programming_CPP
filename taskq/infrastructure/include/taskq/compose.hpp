#pragma once

#include <chrono>
#include <cstddef>
#include <filesystem>
#include <memory>
#include <optional>

#include "taskq/clock.hpp"
#include "taskq/engine_kind.hpp"
#include "taskq/kafka_publisher.hpp"
#include "taskq/retry_policy.hpp"
#include "taskq/service.hpp"
#include "taskq/task_directory.hpp"

namespace taskq {

// Этап 9: точка сборки (composition root). Единственное место ядра, где
// создаются конкретные классы: индекс по номеру по имени движка, файловый
// журнал по пути, часы. Всё остальное получает зависимости готовыми и знает
// их только по интерфейсам.
struct Config {
    std::optional<std::filesystem::path> log;                         // --log
    EngineKind engine = EngineKind::Std;                               // --engine
    std::chrono::seconds lease_timeout = Service::default_lease_timeout;   // --lease
    RetryPolicy retry;                                                  // --retries, --backoff
    // Этап 10: публикация событий в Kafka. Пусто — события не публикуются
    // (--events включает, --brokers и --topic уточняют).
    std::optional<KafkaOptions> events;
    // Этап 11: число шардов очередей (--shards); 1 — всё под одним
    // мьютексом, базовая линия замера. Полосы индекса «номер → шард».
    std::size_t shards = 16;
    std::size_t stripes = TaskDirectory::default_stripes;
    // Этап 11: период фонового сборщика аренд (--reap-ms). Пусто — сборщик
    // не запускается, аренды возвращает только REAP.
    std::optional<std::chrono::milliseconds> reap_period = std::chrono::milliseconds(1000);
};

// Бросает, если журнал не открылся.
//
// Этап 11: сервис не перемещается (мьютексы, потоки) и отдаётся по
// unique_ptr.
[[nodiscard]] std::unique_ptr<Service> make_service(const Config& config, const IClock& clock = system_clocks());

}  // namespace taskq
