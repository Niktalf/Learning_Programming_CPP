#include "taskq/compose.hpp"

#include <algorithm>
#include <memory>
#include <utility>
#include <vector>

#include "taskq/async_log.hpp"
#include "taskq/engines.hpp"
#include "taskq/errors.hpp"
#include "taskq/log.hpp"

namespace taskq {

namespace {

// Этап 10: издатель событий по конфигурации. Адаптер Kafka собирается
// только с TASKQ_KAFKA=ON; без него сервис работает, но событий не шлёт.
[[nodiscard]] std::unique_ptr<IEventPublisher> make_publisher(const Config& config) {
    if (!config.events) {
        return nullptr;
    }
#ifdef TASKQ_WITH_KAFKA
    return make_kafka_publisher(*config.events);
#else
    throw TaskQError("events requested, but taskq was built without Kafka (TASKQ_KAFKA=OFF)");
#endif
}

}  // namespace

std::unique_ptr<Service> make_service(const Config& config, const IClock& clock) {
    // Этап 11: файл журнала пишет поток AsyncLogSink (Active Object), а
    // Service только ставит записи в его очередь — под замком шарда, где
    // файлу делать нечего.
    std::unique_ptr<ILogSink> log;
    if (config.log) {
        log = std::make_unique<AsyncLogSink>(std::make_unique<AppendOnlyLog>(*config.log));
    }
    std::vector<TaskStore> shards;
    shards.reserve(std::max<std::size_t>(config.shards, 1));
    for (std::size_t i = 0; i < std::max<std::size_t>(config.shards, 1); ++i) {
        shards.emplace_back(make_task_index<TaskStore::IndexEntry>(config.engine), clock);
    }
    auto service = std::make_unique<Service>(std::move(shards), clock, std::move(log), config.retry,
                                             make_publisher(config), config.stripes);
    service->set_lease_timeout(config.lease_timeout);
    // Этап 12: события — через очередь без блокировок и поток издателя.
    service->start_notifier();
    if (config.reap_period) {
        service->start_reaper(*config.reap_period);
    }
    return service;
}

}  // namespace taskq
