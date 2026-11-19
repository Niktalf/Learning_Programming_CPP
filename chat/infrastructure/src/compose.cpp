#include "chat/compose.hpp"

#include <memory>
#include <utility>
#include <vector>

#include "chat/async_log.hpp"
#include "chat/engines.hpp"
#include "chat/file_archive.hpp"
#include "chat/errors.hpp"
#include "chat/log.hpp"

namespace chat {

namespace {

// Этап 10: издатель событий по конфигурации. Адаптер Kafka собирается
// только с CHAT_KAFKA=ON; без него сервер работает, но событий не шлёт.
[[nodiscard]] std::unique_ptr<IEventPublisher> make_publisher(const Config& config) {
    if (!config.events) {
        return nullptr;
    }
#ifdef CHAT_WITH_KAFKA
    return make_kafka_publisher(*config.events);
#else
    throw ChatError("events requested, but chat was built without Kafka (CHAT_KAFKA=OFF)");
#endif
}

}  // namespace

std::unique_ptr<Server> make_server(const Config& config, const IClock& clock) {
    std::unique_ptr<IEventPublisher> events = make_publisher(config);
    // Этап 11: файл журнала пишет поток AsyncLogSink (Active Object), а
    // Server только ставит записи в его очередь — под замком шарда, где
    // файлу делать нечего.
    std::unique_ptr<ILogSink> log;
    if (config.log) {
        log = std::make_unique<AsyncLogSink>(std::make_unique<AppendOnlyLog>(*config.log));
    }
    std::unique_ptr<IArchiveSink> archive;
    if (config.archive) {
        archive = std::make_unique<FileArchive>(*config.archive);
    }
    const auto make_store = [&] {
        return ChatStore(make_chat_store<ChatStore::Room>(config.engine), config.history_capacity, clock);
    };
    std::unique_ptr<Server> server;
    if (config.shards <= 1) {
        server = std::make_unique<Server>(make_store(), std::move(log), std::move(events), std::move(archive));
    } else {
        // Шарды комнат и отдельное хранилище-реестр ников.
        std::vector<ChatStore> shards;
        shards.reserve(config.shards);
        for (std::size_t i = 0; i < config.shards; ++i) {
            shards.push_back(make_store());
        }
        server = std::make_unique<Server>(std::move(shards), make_store(), std::move(log), std::move(events),
                                          std::move(archive));
    }
    if (config.idle_timeout) {
        server->start_sweeper(config.sweep_period, *config.idle_timeout);
    }
    return server;
}

}  // namespace chat
