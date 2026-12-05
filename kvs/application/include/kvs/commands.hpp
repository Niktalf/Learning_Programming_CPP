#pragma once

#include <string_view>

#include "kvs/call.hpp"
#include "kvs/registry.hpp"
#include "kvs/sharded_store.hpp"

namespace kvs {

// Этап 6: все команды хранилища — в одном реестре. Добавить команду — одна
// строка регистрации в application/src/commands.cpp и функция-обработчик рядом с ней.
//
// Этап 11: контекст команды — Call (call.hpp): набор шардов и то, что
// сделать под замком шарда после удавшегося изменения.
[[nodiscard]] const CommandRegistry<Call>& commands();

// Предел KEYS по умолчанию: таблица может быть огромной, и выдавать её
// целиком в ответ на опечатку в образце — плохая идея.
inline constexpr std::size_t default_keys_limit = 100;

// Разобрать и сразу исполнить одну строку: лексер, затем реестр. Строка
// живёт всё время вызова, поэтому временная здесь безопасна. Используют
// восстановление из журнала и тесты; сервер идёт через кэш запросов.
//
// Этап 11: без журнала и событий — так команды исполняет восстановление.
[[nodiscard]] Response execute(ShardedStore& store, std::string_view line);
[[nodiscard]] Response execute(Store& store, std::string_view line);

}  // namespace kvs
