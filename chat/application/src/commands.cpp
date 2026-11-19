#include "chat/commands.hpp"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <format>
#include <iterator>
#include <limits>
#include <optional>
#include <ranges>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "chat/errors.hpp"
#include "chat/message.hpp"
#include "chat/reply.hpp"

namespace chat {
namespace {

// Этап 9: формат ответа — дело Reply (reply.hpp, Pure Fabrication).
[[nodiscard]] Response ok(std::string text) {
    return Reply::ok(std::move(text));
}

// Сообщение вида :thumbsup: — реакция, а не текст. Отдельной команды для
// реакций в постановке нет; так её и отправляют в большинстве чатов.
[[nodiscard]] bool is_reaction(std::string_view text) noexcept {
    if (text.size() < 3 || text.front() != ':' || text.back() != ':') {
        return false;
    }
    // Этап 8: all_of вместо цикла с ранним выходом.
    return std::ranges::all_of(text.substr(1, text.size() - 2), [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' ||
               c == '+' || c == '-';
    });
}

[[nodiscard]] MessagePtr make_message(const std::string& author, std::string_view text) {
    if (is_reaction(text)) {
        return make_reaction(author, std::string(text.substr(1, text.size() - 2)));
    }
    return make_text(author, std::string(text));
}

// Комната существует, и участник в ней состоит. Одна точка, где отказ
// превращается в исключение, — чтобы не повторять проверку в каждой команде.
//
// Этап 11: членство — по объекту пользователя, а не по нику: реестр ников не
// нужен, и шард проверяет его сам.
void require_member(const ChatStore& store, std::string_view room, const std::shared_ptr<User>& user) {
    if (!store.contains(room)) {
        throw UnknownRoomError(std::string(room));
    }
    if (!store.is_member(room, user)) {
        throw NotMemberError(std::string(room), user->nick());
    }
}

void require_room(const ChatStore& store, std::string_view room) {
    if (!store.contains(room)) {
        throw UnknownRoomError(std::string(room));
    }
}

// Сложение с проверкой переполнения. Необходимость нашёл фаззер этапа 3:
// переполнение знакового целого — неопределённое поведение.
[[nodiscard]] std::int64_t checked_add(std::string_view room, std::size_t index,
                                       std::int64_t current, std::int64_t by) {
    constexpr std::int64_t max = std::numeric_limits<std::int64_t>::max();
    constexpr std::int64_t min = std::numeric_limits<std::int64_t>::min();
    if ((by > 0 && current > max - by) || (by < 0 && current < min - by)) {
        throw CounterOverflowError(std::string(room), index, current, by);
    }
    return current + by;
}

// Сообщение с идентификатором от хранилища. Все отправки идут через эту
// функцию: сообщение без идентификатора в истории не появляется.
//
// Этап 11: номер — от шардированного чата, общий на все шарды.
[[nodiscard]] MessagePtr stamped(ShardedChat& chat, MessagePtr message) {
    message->assign_id(chat.next_message_id(message->author()));
    return message;
}

[[nodiscard]] MessagePtr notice(ShardedChat& chat, const std::string& author, std::string text) {
    return stamped(chat, make_notice(author, std::move(text)));
}

// Запись журнала: комнаты через запятую, автор и текст через табуляцию.
// Табуляции в тексте быть не может — convert отвергает управляющие символы.
[[nodiscard]] std::string record_of(const std::string& author, const RoomList& rooms,
                                    std::string_view text) {
    const auto names = std::ranges::to<std::string>(rooms.rooms | std::views::join_with(','));
    return std::format("{}\t{}\t{}", names, author, text);
}

// --- Обработчики. Первый параметр — контекст, остальные — аргументы
// команды; реестр разбирает их по типам параметров сам. -------------------

//
// Этап 11: каждая команда в одной комнате — целиком под замком её шарда
// (Context::on_room). Вход и уведомление о нём — одна секция: между ними
// никто не напишет в комнату, и в истории уведомление стоит сразу за входом.
//
// Этап 12: создание комнаты — под пределом max-rooms. Счётчик комнат один на
// все шарды, а шард у команды один: пересчитать комнаты других шардов значило
// бы захватывать их под своим замком, в произвольном порядке. Поэтому место
// под комнату занимается атомарно, fetch_add: два потока, создающие
// последнюю разрешённую комнату одновременно, получат разные значения, и
// второй откажется. Порядок relaxed: точность предела даёт неделимость
// fetch_add, а не порядок памяти, — по счётчику никто не читает других
// данных. Комнаты не удаляются, поэтому счётчик созданных — это и число
// существующих.
Response join(Context& call, RoomName room) {
    const std::shared_ptr<User>& user = call.user();
    const std::string nick = call.session.nick;
    const std::size_t max_rooms = call.config().max_rooms;
    Metrics* const metrics = call.runtime() != nullptr ? &call.runtime()->metrics : nullptr;
    return call.on_room(room.name, [&](ChatStore& shard) {
        const bool creates = !shard.contains(room.name);
        if (creates && metrics != nullptr) {
            const std::uint64_t taken = metrics->rooms.fetch_add(1, std::memory_order_relaxed);
            if (max_rooms != 0 && taken >= max_rooms) {
                metrics->rooms.fetch_sub(1, std::memory_order_relaxed);
                throw ChatError(std::format("room limit reached: {}", max_rooms));
            }
        }
        try {
            if (shard.join(room.name, user)) {
                shard.post(room.name, notice(call.chat, nick, nick + " joined"));
            }
        } catch (...) {
            if (creates && metrics != nullptr && !shard.contains(room.name)) {
                metrics->rooms.fetch_sub(1, std::memory_order_relaxed);   // комната так и не появилась
            }
            throw;
        }
        return ok("OK");
    });
}

Response leave(Context& call, RoomName room) {
    const std::shared_ptr<User>& user = call.user();
    const std::string nick = call.session.nick;
    return call.on_room(room.name, [&](ChatStore& shard) {
        require_member(shard, room.name, user);
        shard.leave(room.name, user);
        shard.post(room.name, notice(call.chat, nick, nick + " left"));
        return ok("OK");
    });
}

// /msg #a,#b текст: RoomList — один токен со списком, Tail — весь остаток.
//
// Этап 11: комнаты рассылки — в разных шардах. Все их шарды захватываются
// разом, по возрастанию номера (ShardedChat::with_rooms, тесты Deadlock.*).
// Сильная гарантия поверх шардов — двумя фазами: каждый шард готовит свою
// часть рассылки (prepare_post — может бросить), и, только когда готовы
// все, каждая фиксируется (commit — не бросает). Отказ на втором шарде
// откатывает подготовку первого, и сообщение не появится нигде.
//
// Этап 12: предел длины — из конфигурации (CONFIG). После фиксации под теми же
// замками рассылка ставится в очередь исходящих: по строке каждому участнику
// комнаты, кроме автора. Порядок постановки под замком шарда — порядок
// сообщений комнаты, и получатель увидит их в том же порядке.
Response message(Context& call, RoomList rooms, Tail text) {
    const std::shared_ptr<User>& user = call.user();
    const std::size_t max_message = call.config().max_message;
    if (max_message != 0 && text.text.size() > max_message) {
        throw ChatError(std::format("message is {} bytes, max-message is {}", text.text.size(), max_message));
    }
    return call.on_rooms(rooms.rooms, [&](ShardedChat::Locked& locked) {
        // Все проверки — до рассылки: отказ в третьей комнате не должен
        // оставить сообщение в первых двух.
        std::ranges::for_each(rooms.rooms, [&](std::string_view room) {
            require_member(locked.shard_for(room), room, user);
        });
        MessagePtr original = stamped(call.chat, make_message(call.session.nick, text.text));
        std::vector<ChatStore::PreparedPost> prepared;
        prepared.reserve(locked.indices().size());
        for (const std::size_t index : locked.indices()) {
            std::vector<std::string_view> own;
            std::ranges::copy_if(rooms.rooms, std::back_inserter(own),
                                 [&](std::string_view room) { return call.chat.shard_of(room) == index; });
            prepared.push_back(locked.shard(index).prepare_post(own, duplicate(original)));
        }
        for (ChatStore::PreparedPost& part : prepared) {
            part.commit();
        }
        // В журнал — только успешно отправленные сообщения, под теми же
        // замками: порядок в журнале — порядок в историях. Если запись не
        // удалась, сообщение уже в истории, а клиент получит ошибку; журнал
        // до исполнения (write-ahead) этого не допускает, но требует отката.
        // Курс вернётся к этому на этапе 17.
        call.journal(record_of(call.session.nick, rooms, text.text));
        for (const std::string_view room : rooms.rooms) {
            std::vector<std::shared_ptr<User>> recipients = locked.shard_for(room).members(room).value_or(
                std::vector<std::shared_ptr<User>>{});
            std::erase(recipients, user);
            call.deliver(recipients, std::format("{} {}: {}", room, call.session.nick, text.text));
        }
        return ok("OK");
    });
}

Response who(Context& call, RoomName room) {
    const auto members = call.on_room(room.name, [&](const ChatStore& shard) { return shard.members(room.name); });
    if (!members) {
        throw UnknownRoomError(std::string(room.name));
    }
    const auto nicks = *members | std::views::transform([](const auto& user) { return user->nick(); });
    return Reply::lines(std::ranges::to<std::vector<std::string>>(nicks));
}

// /history #room [limit] [nick]: два необязательных аргумента подряд — и
// арность «от 1 до 3» реестр выводит сам.
Response history(Context& call, RoomName room, std::optional<std::size_t> limit,
                 std::optional<Nick> author) {
    // Этап 11: ответ собирается под замком шарда. Entry — ссылка на слот
    // кольцевого буфера истории; отпусти замок до форматирования — и /msg из
    // другого потока вытеснит сообщение и положит в слот новое, пока мы его
    // печатаем. Это поймал нагрузочный тест: разыменование пустого
    // unique_ptr при полной истории (tests/concurrency/test_load.cpp).
    return call.on_room(room.name, [&](const ChatStore& shard) {
        const auto selected = shard.history_where(
            room.name, [&author](const MessagePtr& item) { return !author || item->author() == author->name; },
            limit.value_or(default_history_limit));
        if (!selected) {
            throw UnknownRoomError(std::string(room.name));
        }
        return Reply::history(*selected, false);
    });
}

// Этап 8: история по времени. /since #room <ms> [limit] — первые limit
// сообщений с отметкой не раньше ms; /until #room <ms> [limit] — последние
// limit сообщений с отметкой не позже ms. Отметка — миллисекунды от эпохи,
// она печатается в каждой строке ответа: так её можно взять для следующего
// запроса. Поиск — по индексу по времени, красно-чёрному дереву.
Response since(Context& call, RoomName room, std::uint64_t moment, std::optional<std::size_t> limit) {
    // Под замком, как /history: Entry ссылается в историю шарда.
    return call.on_room(room.name, [&](const ChatStore& shard) {
        const auto selected =
            shard.history_between(room.name, moment, std::numeric_limits<std::uint64_t>::max(),
                                  limit.value_or(default_history_limit), ChatStore::Window::Earliest);
        if (!selected) {
            throw UnknownRoomError(std::string(room.name));
        }
        return Reply::history(*selected, true);
    });
}

Response until(Context& call, RoomName room, std::uint64_t moment, std::optional<std::size_t> limit) {
    return call.on_room(room.name, [&](const ChatStore& shard) {
        const auto selected = shard.history_between(room.name, 0, moment, limit.value_or(default_history_limit),
                                                    ChatStore::Window::Latest);
        if (!selected) {
            throw UnknownRoomError(std::string(room.name));
        }
        return Reply::history(*selected, true);
    });
}

Response type_of(Context& call, RoomName room, std::size_t index) {
    return call.on_room(room.name, [&](const ChatStore& shard) {
        require_room(shard, room.name);
        const auto item = shard.message_at(room.name, index);
        if (!item) {
            throw MessageNotFoundError(std::string(room.name), index);
        }
        return ok(std::string(item->get()->type_name()));
    });
}

//
// Этап 11: счётчик реакции меняется на месте, внутри истории, — и только под
// замком шарда: два /react из двух потоков иначе прочли бы одно значение.
Response react_in(ChatStore& shard, RoomName room, std::size_t index, std::optional<std::int64_t> step);

Response react(Context& call, RoomName room, std::size_t index, std::optional<std::int64_t> step) {
    return call.on_room(room.name, [&](ChatStore& shard) { return react_in(shard, room, index, step); });
}

Response react_in(ChatStore& shard, RoomName room, std::size_t index, std::optional<std::int64_t> step) {
    require_room(shard, room.name);
    const auto item = shard.message_at(room.name, index);
    if (!item) {
        throw MessageNotFoundError(std::string(room.name), index);
    }
    // Этап 4: вид сообщения определяет класс, проверка — dynamic_cast.
    IMessage& target = *item->get();
    auto* const reaction = dynamic_cast<ReactionMessage*>(&target);
    if (reaction == nullptr) {
        throw TypeMismatchError(std::string(room.name), index, "reaction",
                                std::string(target.type_name()));
    }
    // Сначала вычисляем, потом присваиваем: бросок из checked_add оставляет
    // счётчик прежним.
    reaction->set_count(checked_add(room.name, index, reaction->count(), step.value_or(1)));
    return ok(std::to_string(reaction->count()));
}

// /topic #room — показать, /topic #room "тема" — установить. Тема из
// нескольких слов — в кавычках: без них токенов больше трёх, и реестр
// отвергнет строку с подсказкой. Это лучше, чем молча взять первое слово.
Response topic(Context& call, RoomName room, std::optional<Text> text) {
    if (!text) {
        const auto current = call.on_room(room.name, [&](const ChatStore& shard) { return shard.topic(room.name); });
        if (!current) {
            throw UnknownRoomError(std::string(room.name));
        }
        return ok(current->empty() ? "(no topic)" : *current);
    }
    const std::shared_ptr<User>& user = call.user();
    const std::string nick = call.session.nick;
    return call.on_room(room.name, [&](ChatStore& shard) {
        require_member(shard, room.name, user);
        // Сначала уведомление, потом тема: post может бросить, а
        // присваивание перемещением — нет. В обратном порядке бросок post
        // оставил бы тему сменённой без следа в истории.
        std::string value(text->text);
        shard.post(room.name, notice(call.chat, nick, nick + " set topic: " + value));
        shard.set_topic(room.name, std::move(value));
        return ok("OK");
    });
}

//
// Этап 11: смена ника — дело реестра, комнат она не касается: они держат
// объект пользователя, а ник у объекта меняется под его собственным
// мьютексом (user.hpp).
Response nick(Context& call, Nick next) {
    std::string name(next.name);
    static_cast<void>(call.user());
    call.chat.with_registry([&](ChatStore& registry) { registry.rename(call.session.nick, name); });
    // Сессия меняется последней: если rename бросил, ник прежний и в реестре,
    // и в сессии.
    call.session.nick = std::move(name);
    return ok("OK, you are " + call.session.nick);
}

// --- Домашнее задание этапа 6: две новые команды, по строке регистрации. --

// /kick #room nick: исключить участника. Исключение и уведомление о нём —
// одна операция хранилища kick, а не leave и затем post: если бы post
// бросил, участник уже был бы исключён, а в истории об этом ничего. Сильная
// гарантия — внутри kick.
//
// Этап 11: исключаемого ищет реестр — до входа в комнату, не изнутри неё:
// реестр и шард не захватываются вложенно (sharded_chat.hpp).
Response kick(Context& call, RoomName room, Nick target) {
    const std::shared_ptr<User>& user = call.user();
    const std::string nick = call.session.nick;
    if (target.name == nick) {
        throw ChatError("you cannot kick yourself (use /leave)");
    }
    const std::shared_ptr<User> victim = call.chat.find_user(target.name);
    return call.on_room(room.name, [&](ChatStore& shard) {
        require_member(shard, room.name, user);
        if (!victim) {
            throw NotMemberError(std::string(room.name), std::string(target.name));
        }
        shard.kick(room.name, victim, notice(call.chat, nick, nick + " kicked " + std::string(target.name)));
        return ok("OK");
    });
}

// /rooms [after] [count]: страница комнат по алфавиту с числом живых
// участников. Этап 8: с курсором. Курсор — имя последней комнаты
// предыдущей страницы; если за страницей есть ещё, последняя строка ответа
// подсказывает следующий запрос. Страница — upper_bound по упорядоченному
// индексу имён и take, число участников — count_if, строки — transform:
// ни одного ручного цикла.
//
// Этап 11: у каждого шарда своя страница; общая — слияние их по имени с тем
// же размером. Число участников считается под замком шарда комнаты, пока
// её страница собирается. Не снимок: шарды проходятся по одному.
Response rooms(Context& call, std::optional<RoomName> after, std::optional<std::size_t> count) {
    const std::size_t size = count.value_or(default_rooms_page);
    std::vector<std::pair<std::string, std::size_t>> found;
    bool more = false;
    call.chat.for_each_shard([&](std::size_t, const ChatStore& shard) {
        const auto page = shard.room_page(after ? std::optional(after->name) : std::nullopt, size);
        more = more || page.more;
        for (const std::string& name : page.names) {
            found.emplace_back(name, shard.live_members(name));
        }
    });
    std::ranges::sort(found);
    if (found.size() > size) {
        found.resize(size);
        more = true;
    }
    std::vector<std::string> lines;
    lines.reserve(found.size() + 1);
    std::ranges::transform(found, std::back_inserter(lines), [](const auto& room) {
        return std::format("{} ({})", room.first, room.second);
    });
    if (more) {
        lines.push_back(std::format("(more: /rooms {} {})", found.back().first, size));
    }
    return Reply::lines(lines, "(no rooms)");
}

// --- Этап 9 ---------------------------------------------------------------

// /whois nick: простой пользователя — секунд с его последней команды, как
// idle в WHOIS у IRC. Время — монотонное, от часов хранилища (IClock):
// тест сдвигает подставные часы и получает ответ мгновенно.
Response whois(Context& call, Nick target) {
    const auto idle = call.chat.with_registry([&](const ChatStore& registry) { return registry.idle_time(target.name); });
    if (!idle) {
        throw UnknownUserError(std::string(target.name));
    }
    return ok(std::format("{}, idle {}s", target.name,
                          std::chrono::duration_cast<std::chrono::seconds>(*idle).count()));
}

// --- Этап 11 ---------------------------------------------------------------

// /archive #room: выгрузить историю комнаты в файл. Ответ — сразу, работа —
// в фоне (Server::archive, std::promise); итог — командой /archived. Ролей
// в чате нет, и выгрузить может любой вошедший — как и прочитать историю.
Response archive(Context& call, RoomName room) {
    static_cast<void>(call.user());
    if (call.admin() == nullptr) {
        throw ChatError("/archive is not available here");
    }
    return ok(call.admin()->start_archive(room.name) ? "archive started" : "archive already running");
}

Response archived(Context& call, RoomName room) {
    if (call.admin() == nullptr) {
        throw ChatError("/archived is not available here");
    }
    return ok(call.admin()->archive_status(room.name));
}

// --- Этап 12 ----------------------------------------------------------------

// /stats: счётчики метрик. Без сервера (execute в тестах) их нет.
Response stats(Context& call) {
    if (call.runtime() == nullptr) {
        throw ChatError("/stats is not available here");
    }
    return ok(call.runtime()->metrics.to_string());
}

// /config — текущая конфигурация; /config set name value — новая версия.
// Новая строится целиком и публикуется одной записью указателя с release
// (Published::update): поток, читающий конфигурацию в это время, видит
// прежнюю или новую, но не смесь полей. Чтение-изменение-публикация — под
// мьютексом писателей: три связанных поля не заменить атомиками.
Response configure(Context& call, std::optional<std::string_view> action, std::optional<std::string_view> name,
                   std::optional<std::string_view> value) {
    if (call.runtime() == nullptr) {
        throw ChatError("/config is not available here");
    }
    if (!action) {
        return ok(call.runtime()->config.get().to_string());
    }
    if (*action == "set" && name && value) {
        std::optional<std::string> problem;
        call.runtime()->config.update([&](RuntimeConfig& next) {
            problem = set_field(next, *name, *value);
            return !problem;
        });
        if (problem) {
            throw ChatError(*problem);
        }
        return ok("OK");
    }
    throw ChatError("usage: /config | /config set <name> <value>");
}

// /inbox: что доставили этой сессии с прошлого /inbox. На этапе 15 это
// сделает сетевая сессия сама, записью в сокет.
Response inbox(Context& call) {
    const std::vector<std::string> lines = call.user()->take_inbox();
    if (lines.empty()) {
        return ok("(empty)");
    }
    return Reply::lines(lines);
}

}  // namespace

const CommandRegistry<Context>& commands() {
    // Реестр строится один раз, при первом обращении; инициализация
    // локальной статической переменной потокобезопасна по стандарту.
    static const CommandRegistry<Context> registry = [] {
        CommandRegistry<Context> table;
        table.register_command("/join", join)
            .register_command("/leave", leave)
            .register_command("/msg", message)
            .register_command("/stats", stats)
            .register_command("/config", configure)
            .register_command("/inbox", inbox)
            .register_command("/who", who)
            .register_command("/history", history)
            .register_command("/type", type_of)
            .register_command("/react", react)
            .register_command("/topic", topic)
            .register_command("/nick", nick)
            .register_command("/kick", kick)
            .register_command("/rooms", rooms)
            .register_command("/since", since)
            .register_command("/until", until)
            .register_command("/whois", whois)
            .register_command("/archive", archive)
            .register_command("/archived", archived);
        return table;
    }();
    return registry;
}

Response execute(ShardedChat& chat, Session& session, std::string_view line) {
    Context call(chat, session);
    return commands().bind(line)(call);
}

// Однопоточный путь прошлых этапов — для тестов с одним хранилищем: на
// время команды оно становится единственным шардом и реестром и
// возвращается на место, даже если команда бросила.
Response execute(ChatStore& store, Session& session, std::string_view line) {
    ShardedChat one(std::move(store));
    struct GiveBack {
        ShardedChat& from;
        ChatStore& to;
        ~GiveBack() { to = std::move(from).release_single(); }
    } const give_back{one, store};
    return execute(one, session, line);
}

}  // namespace chat
