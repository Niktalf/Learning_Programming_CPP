#pragma once

#include <algorithm>
#include <chrono>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <generator>
#include <iterator>
#include <limits>
#include <memory>
#include <optional>
#include <ranges>
#include <set>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include "chat/chat_data.hpp"
#include "chat/clock.hpp"
#include "chat/concepts.hpp"
#include "chat/errors.hpp"
#include "chat/events.hpp"
#include "chat/message.hpp"
#include "chat/message_id.hpp"
#include "chat/message_ids.hpp"
#include "chat/ring_buffer.hpp"
#include "chat/user.hpp"

namespace chat {

// Хранилище параметризовано типом элемента истории по одной практической
// причине: в тестах вместо MessagePtr подставляется инструментированный тип,
// считающий копирования и перемещения. Без этого утверждение «добавление
// временного сообщения не копирует» проверить нечем.
// Этап 5: что хранилище требует от элемента истории. Рассылка делает копии
// функцией duplicate — для unique_ptr<IMessage> это clone, для копируемых
// тестовых типов обычное копирование, — и переносит их в истории
// перемещением, которое бросать не должно. Концепция объявлена здесь, а не в
// concepts.hpp: ей нужна видимая перегрузка duplicate из message.hpp.
template <class M>
//
// Этап 7: и присваивание перемещением без исключений — полная история
// вытесняет самое старое сообщение присваиванием поверх него, и в фазе
// фиксации рассылки оно не должно бросать.
//
// Этап 8: и отметка времени — по ней строится индекс истории по времени
// (HISTORY SINCE и UNTIL). Для сообщения это время из его идентификатора,
// для тестовых типов — то, что они скажут.
concept HistoryItem = std::is_nothrow_move_constructible_v<M> &&
                      std::is_nothrow_move_assignable_v<M> && requires(const M& message) {
    { duplicate(message) } -> std::same_as<M>;
    { timestamp_of(message) } -> std::same_as<std::uint64_t>;
};

template <HistoryItem M>
class BasicChatStore {
public:
    // Этап 7: история — кольцевой буфер ограниченной ёмкости (ring_buffer.hpp,
    // выбор по замерам — docs/benchmarks.md).
    using History = RingBuffer<M>;

    // Этап 4: участники — наблюдатели, а не владельцы. Пользователями владеет
    // реестр (shared_ptr), комната хранит weak_ptr. Ушедший пользователь
    // исчезает из реестра, и комната его больше не удерживает.
    //
    // std::owner_less сравнивает weak_ptr по контрольному блоку, а не по
    // значению указателя, и сравнение остаётся корректным, даже когда объект
    // уже уничтожен. Поэтому истёкший weak_ptr можно хранить в set и найти,
    // чтобы удалить.
    using Members = std::set<std::weak_ptr<User>, std::owner_less<>>;

    // Этап 8: индекс истории по времени — красно-чёрное дерево (std::set)
    // пар «отметка времени, абсолютный номер сообщения». Номер делает ключ
    // уникальным: у двух сообщений одной миллисекунды разные номера. Пара
    // сравнивается лексикографически, поэтому сообщения одной миллисекунды
    // лежат в порядке отправки. Почему дерево сбалансировано — docs/rbtree.md.
    using TimeIndex = std::set<std::pair<std::uint64_t, std::size_t>>;

    // Комната — история, участники, тема и индекс по времени. Структура, а
    // не класс: её инварианты держит хранилище.
    struct Room {
        explicit Room(std::size_t history_capacity) : history(history_capacity) {}

        History history;
        Members members;
        std::string topic;
        TimeIndex by_time;   // ровно по записи на каждое сообщение в history
    };

    // Открытая адресация переносит комнаты перемещением при рехешировании, и
    // бросок посреди переноса оставил бы таблицу наполовину перестроенной.
    static_assert(std::is_nothrow_move_constructible_v<Room>);

    using Engine = IChatStore<Room>;

    // Сколько сообщений помнит комната по умолчанию.
    static constexpr std::size_t default_history_capacity = 1000;

    using EnginePtr = std::unique_ptr<Engine>;

    // Этап 9: главный конструктор — все зависимости приходят снаружи: данные
    // (IChatStore), ёмкость истории, часы. Хранилище не создаёт свои данные
    // само; собирает объекты точка сборки (infrastructure/src/compose.cpp). Часы не во
    // владении: они живут у точки сборки дольше хранилища, а по умолчанию это
    // единственные на программу SystemClocks.
    explicit BasicChatStore(EnginePtr engine, std::size_t history_capacity = default_history_capacity,
                            const IClock& clock = system_clocks())
        : engine_(std::move(engine)), history_capacity_(history_capacity), clock_(&clock), ids_(clock) {}

    // Удобные конструкторы — для тестов и примеров: данные по имени движка
    // через фабрику make_chat_store, объявленную в chat_data.hpp. Движок по
    // умолчанию — из окружения (default_engine_kind): так весь набор тестов
    // прогоняется на каждом движке без правок. Это осознанно оставленная
    // скрытая зависимость (docs/audit.md, «Что оставлено»).
    BasicChatStore() : BasicChatStore(default_engine_kind()) {}
    explicit BasicChatStore(EngineKind engine) : BasicChatStore(make_chat_store<Room>(engine)) {}
    explicit BasicChatStore(std::size_t history_capacity, EngineKind engine = default_engine_kind())
        : BasicChatStore(make_chat_store<Room>(engine), history_capacity) {}

    [[nodiscard]] std::size_t history_capacity() const noexcept { return history_capacity_; }
    [[nodiscard]] const IClock& clock() const noexcept { return *clock_; }
    [[nodiscard]] std::string_view engine_name() const noexcept { return engine_->name(); }

    bool create_room(std::string room) {
        if (engine_->find_room(room) != nullptr) {
            return false;
        }
        add_room(std::move(room));
        return true;
    }

    // --- Реестр пользователей ----------------------------------------------

    // Регистрация ника. make_shared: объект и контрольный блок — одна
    // аллокация. Обратная сторона для чата: память под User освободится,
    // только когда умрёт и последний weak_ptr, то есть когда истёкшую запись
    // уберёт purge_departed.
    std::shared_ptr<User> register_user(std::string nick) {
        if (engine_->find_user(nick) != nullptr) {
            throw NicknameTakenError(std::move(nick));
        }
        auto user = std::make_shared<User>(nick);
        user->touch(clock_->now());   // вход — тоже активность
        engine_->add_user(std::move(nick), user);
        return user;
    }

    // Реестр перестаёт владеть пользователем: на этапе 15 это отключение
    // клиента. До этапа 11 комнаты об этом не узнавали и не должны были: их
    // weak_ptr истекали сами. С этапа 11 сессия держит shared_ptr на
    // пользователя (горячий путь мимо реестра), и weak_ptr живы, пока жива
    // сессия. Поэтому уход — три шага (Server::disconnect): пометить
    // отключённым, убрать из комнат (depart), освободить ник — этот метод.
    //
    // Этап 10: а подписчики узнают — по событию UserLeft на каждую комнату,
    // где пользователь был. Без событий тот, кто смотрит ленту комнаты, не
    // узнал бы, что участник исчез.
    void release_user(std::string_view nick) {
        const std::shared_ptr<User> user = find_user(nick);
        std::vector<DomainEvent> events = prepare_events([&](std::vector<DomainEvent>& out) {
            if (!user) {
                return;
            }
            for (const std::string& room : room_order_) {
                const Room* const target = engine_->find_room(room);
                if (target != nullptr && target->members.contains(user)) {
                    out.push_back(UserLeft{room, user->nick()});
                }
            }
        });
        engine_->remove_user(nick);
        emit(events);
    }

    [[nodiscard]] bool has_user(std::string_view nick) const { return engine_->find_user(nick) != nullptr; }

    // Пользователь по нику или nullptr.
    [[nodiscard]] std::shared_ptr<User> find_user(std::string_view nick) const {
        const std::shared_ptr<User>* const user = engine_->find_user(nick);
        return user == nullptr ? nullptr : *user;
    }

    // Смена ника. Комнаты хранят ссылку на объект User, а не строку, и смена
    // ника касается одного объекта и одной записи реестра.
    //
    // Сильная гарантия: копия ника для объекта и перенос записи реестра —
    // всё, что может бросить, — до изменения объекта. Перенос записи даёт
    // сильную гарантию сам (chat_data.hpp), а переименование объекта —
    // перемещение строки — не бросает.
    void rename(std::string_view from, std::string to) {
        if (from == to) {
            return;
        }
        if (engine_->find_user(to) != nullptr) {
            throw NicknameTakenError(std::move(to));
        }
        std::shared_ptr<User> user = find_user(from);
        if (!user) {
            throw UnknownUserError(std::string(from));
        }
        std::string nick_for_user = to;   // копия может бросить — ничего не изменено
        engine_->move_user(from, std::move(to));
        user->rename(std::move(nick_for_user));
    }

    [[nodiscard]] std::size_t user_count() const noexcept { return engine_->user_count(); }

    // --- Участники ----------------------------------------------------------

    // Вход в комнату. Несуществующая комната создаётся — в чате войти в
    // новую комнату и значит её завести. Возвращает false, если участник уже
    // был в комнате. Незарегистрированный ник — UnknownUserError.
    bool join(std::string_view room, std::string_view nick) { return join(room, require_user(nick)); }

    // Этап 11: то же по объекту пользователя. Шардам комнат реестр ников не
    // нужен: пользователя им приносит вызывающий, найдя его в реестре
    // (sharded_chat.hpp) или в сессии.
    bool join(std::string_view room, const std::shared_ptr<User>& user) {
        // Единственное место, где комната создаётся неявно. Все остальные
        // операции ищут комнату и отсутствующую не создают.
        Room* target = engine_->find_room(room);
        if (target == nullptr) {
            target = &add_room(std::string(room));
        }
        purge(target->members);
        // Этап 10: событие готовится до изменения — бросок здесь ничего не
        // портит; после вставки остаётся только перенос, который не бросает.
        std::vector<DomainEvent> events = prepare_events([&](std::vector<DomainEvent>& out) {
            if (!target->members.contains(user)) {
                out.push_back(UserJoined{std::string(room), user->nick()});
            }
        });
        const bool inserted = target->members.insert(user).second;
        emit(events);
        return inserted;
    }

    // Выход. false — если комнаты нет или участника в ней не было.
    bool leave(std::string_view room, std::string_view nick) {
        const std::shared_ptr<User> user = find_user(nick);
        return user && leave(room, user);
    }

    bool leave(std::string_view room, const std::shared_ptr<User>& user) {
        Room* const target = engine_->find_room(room);
        if (target == nullptr) {
            return false;
        }
        purge(target->members);
        std::vector<DomainEvent> events = prepare_events([&](std::vector<DomainEvent>& out) {
            if (target->members.contains(user)) {
                out.push_back(UserLeft{std::string(room), user->nick()});
            }
        });
        const bool erased = target->members.erase(user) != 0;
        emit(events);
        return erased;
    }

    [[nodiscard]] bool is_member(std::string_view room, std::string_view nick) const {
        const std::shared_ptr<User> user = find_user(nick);
        return user && is_member(room, user);
    }

    [[nodiscard]] bool is_member(std::string_view room, const std::shared_ptr<User>& user) const {
        const Room* const target = engine_->find_room(room);
        return target != nullptr && target->members.contains(user);
    }

    // Этап 11: пользователь уходит из всех комнат этого хранилища — при
    // выходе из чата и когда его отключил сборщик неактивных сессий. По
    // событию UserLeft на комнату. До этапа 11 выход полагался на то, что
    // weak_ptr комнат истекут сами; но пока пользователя держит его сессия,
    // объект жив, и комнаты продолжали бы считать его участником.
    //
    // Сильная гарантия: события готовятся до первого удаления; удаление из
    // std::set по ключу не бросает.
    void depart(const std::shared_ptr<User>& user) {
        std::vector<Room*> rooms;
        std::vector<DomainEvent> events = prepare_events([&](std::vector<DomainEvent>& out) {
            const std::string nick = user->nick();
            for (const std::string& room : room_order_) {
                Room* const target = engine_->find_room(room);
                if (target != nullptr && target->members.contains(user)) {
                    out.push_back(UserLeft{room, nick});
                }
            }
        });
        for (const std::string& room : room_order_) {
            Room* const target = engine_->find_room(room);
            if (target != nullptr && target->members.contains(user)) {
                rooms.push_back(target);   // может бросить — ничего не изменено
            }
        }
        for (Room* const target : rooms) {
            target->members.erase(user);
        }
        emit(events);
    }

    // Живые участники, по алфавиту. Каждый удержан shared_ptr: пока вызывающий
    // держит результат — например, на время рассылки на этапе 15, —
    // участник не исчезнет посреди операции.
    //
    // Этап 8: алгоритмы вместо цикла. transform — lock каждого weak_ptr
    // (lock, а не expired и затем доступ: между ними объект мог бы умереть);
    // std::erase — идиома erase-remove одной функцией C++20: истёкшие дали
    // nullptr, и они уходят из вектора; sort с проекцией — по нику.
    [[nodiscard]] std::optional<std::vector<std::shared_ptr<User>>>
    members(std::string_view room) const {
        const Room* const target = engine_->find_room(room);
        if (target == nullptr) {
            return std::nullopt;
        }
        std::vector<std::shared_ptr<User>> alive;
        alive.reserve(target->members.size());
        std::ranges::transform(target->members, std::back_inserter(alive),
                               [](const std::weak_ptr<User>& member) { return member.lock(); });
        std::erase(alive, nullptr);
        // Этап 11: ник — копия (User::nick), и сортировать по проекции,
        // которая копирует строку на каждое сравнение, расточительно: ники
        // снимаются один раз, рядом с указателями.
        std::vector<std::pair<std::string, std::shared_ptr<User>>> named;
        named.reserve(alive.size());
        for (std::shared_ptr<User>& user : alive) {
            named.emplace_back(user->nick(), std::move(user));
        }
        std::ranges::sort(named, {}, &std::pair<std::string, std::shared_ptr<User>>::first);
        alive.clear();
        for (auto& [nick, user] : named) {
            alive.push_back(std::move(user));
        }
        return alive;
    }

    // Сколько живых участников — count_if, без сбора вектора. Для /rooms:
    // там нужно число, а не состав.
    [[nodiscard]] std::size_t live_members(std::string_view room) const {
        const Room* const target = engine_->find_room(room);
        if (target == nullptr) {
            return 0;
        }
        return static_cast<std::size_t>(std::ranges::count_if(
            target->members, [](const std::weak_ptr<User>& member) { return !member.expired(); }));
    }

    // Сколько записей в составе комнаты, включая истёкшие. Нужен тестам —
    // чтобы увидеть, что очистка работает.
    [[nodiscard]] std::size_t member_entries(std::string_view room) const {
        const Room* const target = engine_->find_room(room);
        return target == nullptr ? 0 : target->members.size();
    }

    // Очистка истёкших записей во всех комнатах. Без неё составы растут на
    // каждого ушедшего: объекты освобождены, а записи остались. join и
    // leave чистят свою комнату сами; эта функция — для всех сразу.
    std::size_t purge_departed() {
        std::size_t removed = 0;
        engine_->for_each_room([&removed](const std::string&, Room& room) { removed += purge(room.members); });
        return removed;
    }

    // --- Сообщения ----------------------------------------------------------

    // Добавление сообщения. Комнаты создаёт только /join, и отправка
    // в несуществующую комнату — UnknownRoomError.
    //
    // Этап 8: сообщение попадает и в историю, и в индекс по времени, и оба
    // должны измениться вместе. Сильная гарантия по той же схеме, что у
    // рассылки: подготовка (запас ёмкости, узел индекса) может бросить, но
    // не видна снаружи; фиксация не бросает.
    void post(std::string_view room, M message) {
        Room& target = require_room(room);
        std::vector<DomainEvent> events = prepare_events(
            [&](std::vector<DomainEvent>& out) { out.push_back(posted(room, message)); });
        target.history.reserve_one_more();               // может бросить — ничего не изменено
        index_entry(target, message);                    // может бросить — ничего не изменено
        commit_one(target, std::move(message));
        emit(events);
    }

    // Этап 6, домашнее задание: исключение участника и уведомление об этом
    // — одна операция. Сильная гарантия: всё, что может бросить, — поиск,
    // проверки, запас ёмкости истории и узел индекса — до первого изменения.
    // Дальше erase (сравнение owner_less не бросает) и фиксация, которая не
    // бросает.
    //
    // Почему не leave и затем post: бросок post между ними оставил бы
    // участника исключённым без следа в истории. На этапе 11, когда
    // хранилище станет общим для потоков, одна операция — это и один захват
    // мьютекса: между исключением и уведомлением никто не вклинится.
    void kick(std::string_view room, std::string_view nick, M notice) {
        const std::shared_ptr<User> user = find_user(nick);
        if (!user) {
            throw NotMemberError(std::string(room), std::string(nick));
        }
        kick(room, user, std::move(notice));
    }

    void kick(std::string_view room, const std::shared_ptr<User>& user, M notice) {
        Room& target = require_room(room);
        if (!target.members.contains(user)) {
            throw NotMemberError(std::string(room), user->nick());
        }
        // Этап 10: два события одной операции, в порядке фактов: участник
        // вышел, и в комнате появилось уведомление об этом.
        std::vector<DomainEvent> events = prepare_events([&](std::vector<DomainEvent>& out) {
            out.push_back(UserLeft{std::string(room), user->nick()});
            out.push_back(posted(room, notice));
        });
        target.history.reserve_one_more();
        index_entry(target, notice);
        target.members.erase(user);
        commit_one(target, std::move(notice));
        emit(events);
    }

    // Рассылка в несколько комнат с сильной гарантией: сообщение появляется
    // либо во всех комнатах, либо ни в одной.
    //
    // Всё, что может бросить, делается в фазе подготовки, и изменяет только
    // то, что не видно снаружи: поиск комнат, копии сообщения, запас ёмкости
    // в историях и — с этапа 8 — узлы индекса по времени. Узел индекса
    // виден поиску по времени, но указывает на номер, которого ещё нет в
    // истории, и при неудаче подготовки удаляется (erase по итератору не
    // бросает). Фаза фиксации бросить не может — это проверяет компилятор.
    //
    // Полная копия всех комнат с последующим swap дала бы ту же гарантию
    // проще, но ценой копирования всей истории чата на каждое сообщение.
    // Здесь копируется только само сообщение — по разу на комнату.
    // Сравнение подходов — в docs/errors.md.
    void post_many(const std::vector<std::string_view>& rooms, M message) {
        if (rooms.empty()) {
            return;
        }
        prepare_post(rooms, std::move(message)).commit();
    }

    // Этап 11: рассылка в две фазы, открыто. Шардированному чату нужна
    // сильная гарантия поверх нескольких хранилищ: сообщение появляется либо
    // во всех комнатах всех шардов, либо ни в одной. Для этого он готовит
    // рассылку в каждом шарде (prepare_post — может бросить) и, только когда
    // готовы все, фиксирует каждую (commit — не бросает). Подготовка, которую
    // не зафиксировали, откатывается в деструкторе: узлы индекса удаляются,
    // запас ёмкости ненаблюдаем.
    class PreparedPost {
    public:
        PreparedPost(PreparedPost&& other) noexcept
            : store_(std::exchange(other.store_, nullptr)), targets_(std::move(other.targets_)),
              copies_(std::move(other.copies_)), indexed_(std::move(other.indexed_)),
              events_(std::move(other.events_)) {}
        PreparedPost& operator=(PreparedPost&&) = delete;
        PreparedPost(const PreparedPost&) = delete;
        PreparedPost& operator=(const PreparedPost&) = delete;

        ~PreparedPost() {
            if (store_ == nullptr) {
                return;   // зафиксирована или перемещена
            }
            for (std::size_t i = 0; i < indexed_.size(); ++i) {
                targets_[i]->by_time.erase(indexed_[i]);   // erase по итератору не бросает
            }
        }

        // Точка невозврата: только переносы, без выделения памяти.
        void commit() noexcept {
            BasicChatStore* const store = std::exchange(store_, nullptr);
            if (store == nullptr) {
                return;   // пустая рассылка: фиксировать нечего
            }
            store->commit(targets_, copies_);
            store->emit(events_);
        }

    private:
        friend class BasicChatStore;
        PreparedPost() = default;
        BasicChatStore* store_ = nullptr;
        std::vector<Room*> targets_;
        std::vector<M> copies_;
        std::vector<typename TimeIndex::iterator> indexed_;
        std::vector<DomainEvent> events_;
    };

    [[nodiscard]] PreparedPost prepare_post(const std::vector<std::string_view>& rooms, M message) {
        // Фиксация переносит копии в истории перемещением. Бросающее
        // перемещение сделало бы точку невозврата точкой частичной записи.
        static_assert(std::is_nothrow_move_constructible_v<M>,
                      "post_many needs a message type with a noexcept move constructor");
        PreparedPost prepared;
        if (rooms.empty()) {
            return prepared;
        }
        std::vector<Room*>& targets = prepared.targets_;

        // Подготовка, шаг 1: все комнаты существуют, и ни одна не названа
        // дважды. Этап 8: поиск повтора — ranges::contains из C++23.
        targets.reserve(rooms.size());
        for (const std::string_view room : rooms) {
            Room* const target = &require_room(room);
            // Повтор разбор отсекает раньше; здесь он нарушил бы расчёт
            // ёмкости ниже — запас на одно сообщение, а пришло бы два.
            if (std::ranges::contains(targets, target)) {
                throw ChatError("room listed twice: " + std::string(room));
            }
            targets.push_back(target);
        }

        // Шаг 2: копии сообщения — по одной на каждую комнату, кроме
        // последней: ей достаётся оригинал. Здесь бросают копирования.
        // Этап 8: generate_n вместо цикла со счётчиком.
        std::vector<M>& copies = prepared.copies_;
        copies.reserve(targets.size());
        std::ranges::generate_n(std::back_inserter(copies), static_cast<std::ptrdiff_t>(targets.size() - 1),
                                [&message] { return duplicate(message); });
        copies.push_back(std::move(message));

        // Этап 10: события — по одному на комнату, с одним и тем же номером
        // сообщения: это одно сообщение в нескольких комнатах. Готовятся
        // здесь, пока бросок ещё ничего не изменил.
        prepared.events_ = prepare_events([&](std::vector<DomainEvent>& out) {
            for (std::size_t i = 0; i < rooms.size(); ++i) {
                out.push_back(posted(rooms[i], copies[i]));
            }
        });

        // Шаг 3: запас ёмкости, чтобы push_back при фиксации не выделял
        // память. Ёмкость — не наблюдаемое состояние.
        std::ranges::for_each(targets, [](Room* target) { target->history.reserve_one_more(); });

        // Шаг 4: узлы индекса по времени. Каждая вставка может бросить; тогда
        // уже вставленные удалит деструктор PreparedPost, и индекс прежний.
        // store_ ставится до вставок: с ним деструктор знает, что откатывать.
        prepared.store_ = this;
        prepared.indexed_.reserve(targets.size());
        for (std::size_t i = 0; i < targets.size(); ++i) {
            prepared.indexed_.push_back(index_entry(*targets[i], copies[i]));
        }
        return prepared;
    }

    // Этап 2: вместо сырого указателя — std::optional. Внутри — ссылка через
    // reference_wrapper: std::optional<T&> стандартом не предусмотрен, а
    // копировать историю на каждый запрос недопустимо.
    //
    // Этап 5: имя комнаты — любой NameLike: строка, string_view, литерал.
    template <NameLike N>
    [[nodiscard]] std::optional<std::reference_wrapper<const History>>
    history(const N& room) const {
        const Room* const target = engine_->find_room(name_view(room));
        if (target == nullptr) {
            return std::nullopt;
        }
        return std::cref(target->history);
    }

    // Изменяющий доступ к сообщению нужен команде REACT.
    //
    // Этап 7: index — абсолютный номер сообщения в комнате. Вытесненное
    // сообщение (номер меньше evicted) и ещё не написанное — пустой
    // optional.
    [[nodiscard]] std::optional<std::reference_wrapper<M>>
    message_at(std::string_view room, std::size_t index) {
        Room* const target = engine_->find_room(room);
        if (target == nullptr || !holds(target->history, index)) {
            return std::nullopt;
        }
        return std::ref(target->history[index - target->history.evicted()]);
    }

    [[nodiscard]] std::optional<std::reference_wrapper<const M>>
    message_at(std::string_view room, std::size_t index) const {
        const Room* const target = engine_->find_room(room);
        if (target == nullptr || !holds(target->history, index)) {
            return std::nullopt;
        }
        return std::cref(target->history[index - target->history.evicted()]);
    }

    [[nodiscard]] std::optional<std::string> topic(std::string_view room) const {
        const Room* const target = engine_->find_room(room);
        if (target == nullptr) {
            return std::nullopt;
        }
        return target->topic;
    }

    bool set_topic(std::string_view room, std::string topic) {
        Room* const target = engine_->find_room(room);
        if (target == nullptr) {
            return false;
        }
        target->topic = std::move(topic);
        return true;
    }

    template <NameLike N>
    [[nodiscard]] bool contains(const N& room) const {
        return engine_->find_room(name_view(room)) != nullptr;
    }

    // --- Этап 5: история через ranges --------------------------------------
    //
    // Последние limit сообщений, удовлетворяющих предикату, в хронологическом
    // порядке, вместе с номерами в истории. Конвейер:
    //
    //     enumerate | reverse | filter | take
    //
    // enumerate из C++23 приклеивает к каждому сообщению его номер; reverse
    // идёт от новых к старым; filter отбирает; take останавливает обход, как
    // только набралось limit. Ничего не материализуется до take: на комнате
    // из тысячи сообщений при limit 10 предикат вызывается немногим больше
    // десяти раз. Тест History.PipelineIsLazy проверяет это счётчиком.
    //
    // Возвращаются ссылки внутрь истории: пока результат жив, комнату нельзя
    // менять — тот же урок, что со string_view на этапе 2.
    struct Entry {
        std::size_t index;
        std::reference_wrapper<const M> message;
    };

    template <NameLike N, std::predicate<const M&> Predicate>
    [[nodiscard]] std::optional<std::vector<Entry>> history_where(const N& room,
                                                                  Predicate predicate,
                                                                  std::size_t limit) const {
        const Room* const target = engine_->find_room(name_view(room));
        if (target == nullptr) {
            return std::nullopt;
        }
        // Предел обрезается по размеру истории до того, как попасть в take.
        // take принимает знаковую разность итераторов, и size_t больше
        // PTRDIFF_MAX превратился бы в отрицательное число — нарушение
        // предусловия counted_iterator. Это нашёл фаззер: /history #general
        // 18446744073709551615 ронял отладочную сборку на проверке
        // библиотеки, а в обычной сборке был бы неопределённым поведением.
        const History& history = target->history;
        const auto bounded = static_cast<std::ptrdiff_t>(std::min(limit, history.size()));
        auto selected = history | std::views::enumerate | std::views::reverse |
                        std::views::filter([&predicate](const auto& pair) {
                            return std::invoke(predicate, std::get<1>(pair));
                        }) |
                        std::views::take(bounded);
        // Материализация — обычным циклом, а не std::ranges::to: ranges::to
        // для прямого диапазона проходит его дважды — сначала чтобы узнать
        // размер, — и предикат вызывался бы почти вдвое чаще.
        std::vector<Entry> result;
        for (const auto& [index, message] : selected) {
            // Этап 7: номер — абсолютный: позиция в буфере плюс вытесненные.
            result.push_back(Entry{history.evicted() + static_cast<std::size_t>(index), std::cref(message)});
        }
        std::ranges::reverse(result);   // обратно в хронологический порядок
        return result;
    }

    // --- Этап 8: история по времени ----------------------------------------
    //
    // Сообщения с отметкой времени от since до until включительно — через
    // индекс по времени: lower_bound и upper_bound находят границы за
    // O(log n), между ними — ровно нужные сообщения, без обхода истории.
    // Earliest — первые limit сообщений окна (HISTORY SINCE: «что было с
    // такого-то момента»), Latest — последние limit (HISTORY UNTIL: «что
    // было до такого-то момента»). Результат — в хронологическом порядке.
    enum class Window { Earliest, Latest };

    template <NameLike N>
    [[nodiscard]] std::optional<std::vector<Entry>> history_between(const N& room, std::uint64_t since,
                                                                    std::uint64_t until, std::size_t limit,
                                                                    Window window) const {
        const Room* const target = engine_->find_room(name_view(room));
        if (target == nullptr) {
            return std::nullopt;
        }
        std::vector<Entry> result;
        if (until < since) {
            return result;
        }
        const TimeIndex& index = target->by_time;
        const History& history = target->history;
        const auto first = index.lower_bound({since, 0});
        const auto last = index.upper_bound({until, std::numeric_limits<std::size_t>::max()});
        const auto span = std::ranges::subrange(first, last);
        const auto bounded = static_cast<std::ptrdiff_t>(std::min(limit, index.size()));   // как в history_where
        const auto to_entry = [&history](const std::pair<std::uint64_t, std::size_t>& key) {
            return Entry{key.second, std::cref(history[key.second - history.evicted()])};
        };
        if (window == Window::Earliest) {
            std::ranges::transform(span | std::views::take(bounded), std::back_inserter(result), to_entry);
        } else {
            std::ranges::transform(span | std::views::reverse | std::views::take(bounded),
                                   std::back_inserter(result), to_entry);
            std::ranges::reverse(result);
        }
        return result;
    }

    // Звёздочка этапа 5: история генератором, от новых к старым. Корутина
    // отдаёт сообщения по одному и приостанавливается между ними. Если обход
    // прерван, кадр корутины уничтожается в точке приостановки, и её
    // локальные объекты разрушаются как положено: RAII работает и внутри
    // корутины. Плата — кадр корутины в куче.
    //
    // Генератор смотрит в историю: обходить его можно, только пока комната
    // не меняется. Несуществующая комната — пустая последовательность.
    [[nodiscard]] std::generator<const M&> newest_first(std::string room) const {
        const Room* const target = engine_->find_room(room);
        if (target == nullptr) {
            co_return;
        }
        for (const M& message : target->history | std::views::reverse) {
            co_yield message;
        }
    }

    // Идентификатор для нового сообщения: следующий номер в общей
    // последовательности чата и время по системным часам — его видит
    // пользователь, и по нему работают /since и /until. Этап 9: выдаёт их
    // MessageIdSource (message_ids.hpp); хранилище только передаёт запрос.
    [[nodiscard]] MessageId next_message_id(std::string author) { return ids_.next(std::move(author)); }

    // Этап 11: источник номеров целиком — шардированному чату, который
    // одалживает это хранилище единственным шардом и должен продолжить его
    // нумерацию, а потом вернуть её (sharded_chat.hpp).
    [[nodiscard]] MessageIdSource& message_ids() noexcept { return ids_; }

    // --- Этап 9: активность пользователя ------------------------------------
    //
    // Отметить, что пользователь только что что-то сделал. Время — монотонное
    // (IClock::now()): простой — интервал. Неизвестный ник — ничего: отмечать
    // некого. Зовёт сервер на каждую команду; на этапе 11 по этой отметке
    // будут отключаться неактивные сессии.
    void touch(std::string_view nick) noexcept {
        if (const std::shared_ptr<User>* const user = engine_->find_user(nick)) {
            (*user)->touch(clock_->now());
        }
    }

    // Этап 11: пользователи, бездействующие дольше timeout, — сборщику
    // неактивных сессий. Время — от часов хранилища (IClock): тест сдвигает
    // подставные часы и получает ответ мгновенно.
    [[nodiscard]] std::vector<std::shared_ptr<User>> idle_longer_than(std::chrono::steady_clock::duration timeout) {
        const auto now = clock_->now();
        std::vector<std::shared_ptr<User>> idle;
        engine_->for_each_user([&](const std::string&, const std::shared_ptr<User>& user) {
            if (now - user->last_active() > timeout) {
                idle.push_back(user);
            }
        });
        return idle;
    }

    // Сколько пользователь бездействует; неизвестный ник — пусто.
    [[nodiscard]] std::optional<std::chrono::steady_clock::duration> idle_time(std::string_view nick) const {
        const std::shared_ptr<User>* const user = engine_->find_user(nick);
        if (user == nullptr) {
            return std::nullopt;
        }
        return clock_->now() - (*user)->last_active();
    }

    [[nodiscard]] std::size_t room_count() const noexcept { return engine_->room_count(); }
    [[nodiscard]] bool empty() const noexcept { return engine_->room_count() == 0; }

    // Функтор принимается по значению — как это делают алгоритмы стандартной
    // библиотеки. Именно поэтому лямбда с захватом по значению и mutable не
    // выносит изменения наружу: меняется копия.
    //
    // Этап 8: обход — по упорядоченному индексу имён, поэтому по алфавиту
    // на любом движке.
    template <class F>
    void for_each_room(F fn) const {
        std::ranges::for_each(room_order_, [&](const std::string& name) {
            fn(name, engine_->find_room(name)->history);
        });
    }

    // --- Этап 8: /rooms с курсором -----------------------------------------
    //
    // Страница — не больше count имён по алфавиту строго после after (пусто
    // — с начала) и признак, что за страницей есть ещё. Курсор — имя
    // последней выданной комнаты: клиент передаёт его в следующий запрос.
    // Целиком на алгоритмах: upper_bound — начало страницы, take — её
    // размер, copy — в результат.
    //
    // Курсор-имя надёжнее курсора-номера: комнаты, созданные между вызовами,
    // не сдвигают страницы, и ни одна существующая комната не пропадёт и не
    // повторится. Для сравнения — курсор-номер корзины у SCAN в Redis.
    struct RoomPage {
        std::vector<std::string> names;
        bool more = false;
    };

    [[nodiscard]] RoomPage room_page(std::optional<std::string_view> after, std::size_t count) const {
        const auto first = after ? room_order_.upper_bound(*after) : room_order_.begin();
        const auto available = static_cast<std::size_t>(std::ranges::distance(first, room_order_.end()));
        const std::size_t taken = std::min(count, available);
        RoomPage page;
        page.names.reserve(taken);
        std::ranges::copy(std::ranges::subrange(first, room_order_.end()) |
                              std::views::take(static_cast<std::ptrdiff_t>(taken)),
                          std::back_inserter(page.names));
        page.more = taken < available;
        return page;
    }

    // --- Этап 10: доменные события ------------------------------------------
    //
    // Хранилище порождает события, но не публикует: копит и отдаёт тому, кто
    // спросит (take_events). Публикует Server — после того как команда
    // выполнена. На этапе 11 у хранилища появится мьютекс: события будут
    // забираться под ним, а отправляться после, и держать мьютекс, пока
    // событие уходит в брокер, не придётся.
    //
    // Запись включается явно: хранилищу, которое никто не опрашивает
    // (замеры, тесты), копить события незачем.
    void record_events(bool on) noexcept { recording_ = on; }

    // Этап 11: есть ли что отдавать — чтобы чтение под замком шарда не
    // брало ещё и мьютекс издателя ради пустого вектора.
    [[nodiscard]] bool has_events() const noexcept { return !events_.empty(); }

    [[nodiscard]] std::vector<DomainEvent> take_events() noexcept {
        std::vector<DomainEvent> taken;
        taken.swap(events_);
        return taken;
    }

private:
    // События операции готовятся до первого изменения: make заполняет
    // вектор (может бросить — ничего не изменено), и в очереди хранилища
    // запасается место. Тогда emit после фиксации только переносит — без
    // выделения памяти и без исключений. Запись выключена — make не
    // вызывается, и операция не платит даже за копию строк.
    template <class Make>
    [[nodiscard]] std::vector<DomainEvent> prepare_events(Make make) {
        std::vector<DomainEvent> prepared;
        if (!recording_) {
            return prepared;
        }
        make(prepared);
        const std::size_t needed = events_.size() + prepared.size();
        if (needed > events_.capacity()) {
            // Рост геометрический: запас ровно под одно событие перевыделял
            // бы буфер на каждую операцию.
            events_.reserve(std::max(needed, 2 * events_.capacity()));
        }
        return prepared;
    }

    void emit(std::vector<DomainEvent>& prepared) noexcept {
        for (DomainEvent& event : prepared) {
            events_.push_back(std::move(event));   // место запасено — не бросает
        }
    }

    // Событие о сообщении. Тестовые типы элементов истории автора и текста
    // не имеют — для них поля пустые.
    [[nodiscard]] static MessagePosted posted(std::string_view room, const M& message) {
        if constexpr (requires {
                          message->author();
                          message->to_string();
                          message->type_name();
                          message->id().seq;
                      }) {
            return MessagePosted{std::string(room), message->author(), message->to_string(),
                                 std::string(message->type_name()), message->id().seq};
        } else {
            return MessagePosted{std::string(room), {}, {}, "item", 0};
        }
    }

    [[nodiscard]] std::shared_ptr<User> require_user(std::string_view nick) const {
        std::shared_ptr<User> user = find_user(nick);
        if (!user) {
            throw UnknownUserError(std::string(nick));
        }
        return user;
    }

    Room& require_room(std::string_view room) {
        Room* const target = engine_->find_room(room);
        if (target == nullptr) {
            throw UnknownRoomError(std::string(room));
        }
        return *target;
    }

    // Новая комната — в двух местах: в упорядоченном индексе имён и в
    // движке. Сначала индекс: если бросит он, ничего не изменено; если
    // бросит движок, имя убирается из индекса по итератору — erase по
    // итератору не бросает. Предусловие — комнаты ещё нет.
    Room& add_room(std::string name) {
        const auto ordered = room_order_.insert(name).first;
        try {
            return engine_->add_room(std::move(name), Room(history_capacity_));
        } catch (...) {
            room_order_.erase(ordered);
            throw;
        }
    }

    // Удаление истёкших записей — std::erase_if из C++20. Ошибочный вариант
    // цикла — erase(it) и затем ++it — разобран в tools/invalidation_demo.cpp.
    static std::size_t purge(Members& members) {
        return std::erase_if(members, [](const std::weak_ptr<User>& member) { return member.expired(); });
    }

    [[nodiscard]] static bool holds(const History& history, std::size_t index) noexcept {
        return index >= history.evicted() && index - history.evicted() < history.size();
    }

    // Узел индекса для сообщения, которое станет следующим в комнате. Его
    // абсолютный номер — вытесненные плюс размер: если история полна, после
    // вставки вытесненных станет на одно больше, а размер — тот же.
    static typename TimeIndex::iterator index_entry(Room& room, const M& message) {
        return room.by_time.emplace(timestamp_of(message), room.history.evicted() + room.history.size()).first;
    }

    // Фиксация одного сообщения. Ёмкость запасена, узел индекса вставлен.
    // Если история полна, самое старое сообщение будет вытеснено — его
    // узел уходит из индекса (find и erase по итератору не бросают).
    static void commit_one(Room& room, M message) noexcept {
        if (room.history.full()) {
            const auto oldest = room.by_time.find({timestamp_of(room.history.front()), room.history.evicted()});
            room.by_time.erase(oldest);
        }
        room.history.push_back(std::move(message));
    }

    // Фиксация рассылки. noexcept здесь — контракт: ёмкость запасена,
    // перемещение не бросает, значит не бросает и push_back. Если контракт
    // всё же нарушен, программа завершится через std::terminate. Это лучше,
    // чем чат, в котором часть участников видит сообщение, а часть нет.
    static void commit(const std::vector<Room*>& targets, std::vector<M>& copies) noexcept {
        for (std::size_t i = 0; i < targets.size(); ++i) {
            commit_one(*targets[i], std::move(copies[i]));
        }
    }

    std::unique_ptr<Engine> engine_;
    // Этап 8: упорядоченный индекс имён комнат — красно-чёрное дерево.
    // /rooms выдаёт комнаты по алфавиту страницами, и на этапе 7 ради этого
    // комнаты лежали в std::map. Теперь таблица комнат — хеш-таблица движка
    // (поиск на каждое сообщение), а порядок держит этот индекс: вторая
    // копия каждого имени ради быстрых обоих запросов. Комнаты не удаляются,
    // поэтому индекс меняется только в add_room.
    std::set<std::string, std::less<>> room_order_;
    std::size_t history_capacity_ = default_history_capacity;
    const IClock* clock_;     // этап 9: часы — не во владении
    MessageIdSource ids_;     // этап 9: номера и отметки сообщений
    std::vector<DomainEvent> events_;   // этап 10: события, ещё не отданные Server
    bool recording_ = false;
};

using ChatStore = BasicChatStore<MessagePtr>;
using History = ChatStore::History;

}  // namespace chat
