#pragma once

#include <array>
#include <memory>
#include <span>
#include <string>
#include <string_view>

#include "chat/runtime.hpp"
#include "chat/chat_store.hpp"
#include "chat/errors.hpp"
#include "chat/sharded_chat.hpp"
#include "chat/user.hpp"
#include "chat/journal.hpp"
#include "chat/registry.hpp"

namespace chat {

// Тот, от чьего имени исполняются команды. Пока это ник, занятый в реестре,
// и сам пользователь; на этапе 15 сессия станет сетевым соединением.
//
// Этап 11: сессия держит своего пользователя. Горячему пути — /msg,
// чтению истории — не нужен реестр ников: членство в комнате проверяется
// по объекту, а не по нику, и единственный общий мьютекс реестра
// (sharded_chat.hpp) обходится стороной. Пусто — сессия собрана в тесте по
// одному нику; тогда пользователь ищется в реестре при первой команде.
struct Session {
    std::string nick;
    std::shared_ptr<User> user = nullptr;
};

// Этап 11: что сделать под замком шарда, когда команда изменила комнаты.
// Реализует Server: отдать издателю события шардов и записать сообщение в
// журнал. Под замком — потому что только он задаёт порядок: два сообщения
// одной комнаты должны лечь в журнал и в поток событий в том же порядке, в
// каком попали в историю. Реализация — только в памяти: журнал за ней —
// очередь AsyncLogSink, издатель — очередь клиента брокера (docs/concurrency.md).
class CommitHook {
public:
    virtual ~CommitHook() = default;
    virtual void publish(std::span<ChatStore* const> shards) = 0;
    virtual void journal(std::string_view record) = 0;
    // Этап 12: доставить строку получателям — поставить в очередь исходящих.
    // Вызывается под замком шарда комнаты: порядок постановки — порядок
    // сообщений в комнате. Реализация обязана только ставить в очередь, без
    // ожидания (Server::deliver).
    virtual void deliver(const std::vector<std::shared_ptr<User>>& recipients, const std::string& line) = 0;

protected:
    CommitHook() = default;
    CommitHook(const CommitHook&) = default;
    CommitHook& operator=(const CommitHook&) = default;
};

// Административные операции сервера, нужные командам (/archive). Реализует
// Server.
class AdminPort {
public:
    virtual ~AdminPort() = default;
    // false — выгрузка этой комнаты уже идёт.
    virtual bool start_archive(std::string_view room) = 0;
    [[nodiscard]] virtual std::string archive_status(std::string_view room) = 0;

protected:
    AdminPort() = default;
    AdminPort(const AdminPort&) = default;
    AdminPort& operator=(const AdminPort&) = default;
};

// Контекст исполнения команды: всё, с чем работает обработчик. Ссылки, а
// не владение: чатом и журналом владеет Server, сессией — тот, кто вызвал
// handle.
//
// Этап 11: вместо одного хранилища — шардированный чат. До комнаты
// обработчик добирается только через on_room и on_rooms — под замком её
// шарда, и после его работы под тем же замком уходят события.
class Context {
public:
    // Этап 12: runtime — метрики и конфигурация сервера; без сервера
    // (execute в тестах) — пусто.
    Context(ShardedChat& shards, Session& caller, CommitHook* hook = nullptr, AdminPort* admin = nullptr,
            Runtime* runtime = nullptr) noexcept
        : chat(shards), session(caller), hook_(hook), admin_(admin), runtime_(runtime) {}

    ShardedChat& chat;
    Session& session;

    // Пользователь сессии. Не найден — сессия больше не в чате: её отключил
    // сборщик неактивных сессий или она ни разу не входила.
    [[nodiscard]] const std::shared_ptr<User>& user() {
        if (!session.user) {
            session.user = chat.find_user(session.nick);
        }
        if (!session.user || !session.user->connected()) {
            throw UnknownUserError(session.nick);
        }
        return session.user;
    }

    template <class F>
    decltype(auto) on_room(std::string_view room, F&& fn) {
        return chat.with_room(room, [&](ChatStore& shard) -> decltype(auto) {
            auto result = std::forward<F>(fn)(shard);
            if (hook_ != nullptr && shard.has_events()) {
                const std::array<ChatStore*, 1> one{&shard};
                hook_->publish(one);
            }
            return result;
        });
    }

    template <class F>
    decltype(auto) on_rooms(std::span<const std::string_view> rooms, F&& fn) {
        return chat.with_rooms(rooms, [&](ShardedChat::Locked& locked) -> decltype(auto) {
            auto result = std::forward<F>(fn)(locked);
            if (hook_ != nullptr) {
                std::vector<ChatStore*> shards;
                for (const std::size_t index : locked.indices()) {
                    shards.push_back(&locked.shard(index));
                }
                hook_->publish(shards);
            }
            return result;
        });
    }

    // Запись журнала — вызывать изнутри on_room или on_rooms, под замком.
    void journal(std::string_view record) {
        if (hook_ != nullptr) {
            hook_->journal(record);
        }
    }

    // Доставка — изнутри on_room или on_rooms, под замком (CommitHook::deliver).
    void deliver(const std::vector<std::shared_ptr<User>>& recipients, const std::string& line) {
        if (hook_ != nullptr && !recipients.empty()) {
            hook_->deliver(recipients, line);
        }
    }

    [[nodiscard]] AdminPort* admin() const noexcept { return admin_; }
    [[nodiscard]] Runtime* runtime() const noexcept { return runtime_; }

    // Текущая конфигурация: без сервера — значения по умолчанию. Команда
    // читает её один раз и пользуется этой версией до конца.
    [[nodiscard]] const RuntimeConfig& config() const noexcept {
        static const RuntimeConfig defaults;
        return runtime_ != nullptr ? runtime_->config.get() : defaults;
    }

private:
    CommitHook* hook_;
    AdminPort* admin_;
    Runtime* runtime_;
};

// Этап 6: все команды чата — в одном реестре. Добавить команду — одна
// строка регистрации в application/src/commands.cpp и функция-обработчик рядом с ней.
[[nodiscard]] const CommandRegistry<Context>& commands();

// Разобрать и сразу исполнить одну строку. Строка живёт всё время вызова,
// поэтому временная здесь безопасна. Используют тесты; сервер вызывает
// commands().bind сам, со своим журналом.
[[nodiscard]] Response execute(ChatStore& store, Session& session, std::string_view line);
[[nodiscard]] Response execute(ShardedChat& chat, Session& session, std::string_view line);

constexpr std::size_t default_history_limit = 10;

// Этап 8: сколько комнат на странице /rooms без явного count.
constexpr std::size_t default_rooms_page = 50;

}  // namespace chat
