#include "kvs/compose.hpp"

#include <algorithm>
#include <memory>
#include <optional>
#include <vector>

#include "kvs/async_log.hpp"
#include "kvs/engines.hpp"
#include "kvs/errors.hpp"
#include "kvs/log.hpp"

namespace kvs {

namespace {

// Этап 10: издатель событий по конфигурации. Адаптер Kafka собирается
// только с KVS_KAFKA=ON; без него сервер работает, но событий не шлёт.
[[nodiscard]] std::unique_ptr<IEventPublisher> make_publisher(const Config& config) {
    if (!config.events) {
        return nullptr;
    }
#ifdef KVS_WITH_KAFKA
    return make_kafka_publisher(*config.events);
#else
    throw KvError("events requested, but kvs was built without Kafka (KVS_KAFKA=OFF)");
#endif
}

// Этап 11: шарды. Предел объёма делится поровну, с округлением вверх:
// у каждого шарда свой MemoryBudget, и общего счётчика, за который
// боролись бы все потоки, нет. Цена — шард может упереться в свою долю,
// когда в других место ещё есть (docs/concurrency.md).
[[nodiscard]] ShardedStore make_store(const Config& config, const IClock& clock) {
    const std::size_t count = std::max<std::size_t>(1, config.shards);
    std::optional<std::size_t> share;
    if (config.memory_limit) {
        share = (*config.memory_limit + count - 1) / count;
    }
    std::vector<Store> shards;
    shards.reserve(count);
    for (std::size_t i = 0; i < count; ++i) {
        shards.emplace_back(make_engine<StoreEntry<Value>>(config.engine), share, clock);
    }
    return ShardedStore(std::move(shards));
}

}  // namespace

std::unique_ptr<Server> make_server(const Config& config, const IClock& clock) {
    std::unique_ptr<IEventPublisher> events = make_publisher(config);
    std::unique_ptr<Server> server;
    if (!config.log) {
        server = std::make_unique<Server>(make_store(config, clock), nullptr, nullptr, std::move(events));
    } else {
        // История читается до того, как журнал открыт на дозапись: файл,
        // которого ещё нет, — пустая история, а не ошибка.
        //
        // Этап 11: файл пишет поток AsyncLogSink (Active Object), а Server
        // только ставит записи в его очередь — под замком шарда, где файлу
        // делать нечего.
        const FileHistory history(*config.log);
        server = std::make_unique<Server>(make_store(config, clock),
                                          std::make_unique<AsyncLogSink>(std::make_unique<AppendOnlyLog>(*config.log)),
                                          &history, std::move(events));
    }
    if (config.sweep) {
        server->start_sweeper(*config.sweep);
    }
    return server;
}

}  // namespace kvs
