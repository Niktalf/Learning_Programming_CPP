#pragma once

#include <chrono>
#include <cstddef>
#include <memory>
#include <filesystem>
#include <optional>

#include "chat/clock.hpp"
#include "chat/engine_kind.hpp"
#include "chat/kafka_publisher.hpp"
#include "chat/server.hpp"

namespace chat {

// Этап 9: точка сборки (composition root). Единственное место ядра, где
// создаются конкретные классы: данные чата по имени движка, файловый журнал
// по пути, часы. Всё остальное получает зависимости готовыми и знает их
// только по интерфейсам.
struct Config {
    std::optional<std::filesystem::path> log;                     // --log
    EngineKind engine = EngineKind::Std;                           // --engine
    std::size_t history_capacity = ChatStore::default_history_capacity;
    // Этап 10: публикация событий в Kafka. Пусто — события не публикуются
    // (--events включает, --brokers и --topic уточняют).
    std::optional<KafkaOptions> events;
    // Этап 11: число шардов комнат (--shards). 1 — всё под одним мьютексом:
    // одно хранилище и шард, и реестр, — базовая линия замера.
    std::size_t shards = 16;
    // Этап 11: сборщик неактивных сессий — период прохода и сколько
    // бездействия считать отключением (--idle-timeout=SECONDS). Пусто —
    // сборщик не запускается.
    std::optional<std::chrono::steady_clock::duration> idle_timeout;
    std::chrono::milliseconds sweep_period{1000};
    // Этап 11: каталог для /archive (--archive=DIR). Пусто — команда
    // недоступна.
    std::optional<std::filesystem::path> archive;
};

// Бросает, если журнал не открылся.
//
// Этап 11: сервер не перемещается (мьютексы, потоки) и отдаётся по
// unique_ptr.
[[nodiscard]] std::unique_ptr<Server> make_server(const Config& config, const IClock& clock = system_clocks());

}  // namespace chat
