#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <stdexcept>
#include <utility>

namespace chat {

// Этап 12: структуры без блокировок. В сервере работает очередь исходящих
// сообщений (Server::deliver → поток доставки): её свободные ячейки —
// IndexStack, а сама она — очередь Майкла–Скотта (ms_queue.hpp).
// LockFreeStack — для сравнения в замере и для демонстрации ABA.
//
// Устройство в двух слоях.
//
// IndexStack — стек Трайбера над номерами ячеек заранее выделенной арены.
// Вершина — одно 64-битное атомарное слово: номер ячейки в младших 32 битах
// и счётчик версий в старших. Узлы не освобождаются никогда: память арены
// живёт столько же, сколько стек. Это и есть ответ на вопрос «как безопасно
// освободить снятый узел» в рамках занятия — не освобождать (см. ниже, «Чем
// за это платим»).
//
// LockFreeStack<T> — стек значений: два IndexStack над одной ареной, занятые
// ячейки и свободные. push берёт ячейку из свободных, кладёт в неё значение
// и вносит в занятые; pop — наоборот.

namespace detail {

inline constexpr std::uint32_t no_index = std::numeric_limits<std::uint32_t>::max();

// Вершина стека: номер ячейки и версия в одном слове. Одно слово — потому что
// compare_exchange сравнивает и меняет их вместе, одной инструкцией
// (lock cmpxchg на x86-64). Пара указатель + счётчик в 128 битах потребовала
// бы cmpxchg16b, а std::atomic такого размера у GCC без -mcx16 реализован
// через замок в libatomic — то есть уже не без блокировок.
[[nodiscard]] constexpr std::uint64_t pack(std::uint32_t index, std::uint32_t version) noexcept {
    return (static_cast<std::uint64_t>(version) << 32) | index;
}
[[nodiscard]] constexpr std::uint32_t index_of(std::uint64_t word) noexcept {
    return static_cast<std::uint32_t>(word);
}
[[nodiscard]] constexpr std::uint32_t version_of(std::uint64_t word) noexcept {
    return static_cast<std::uint32_t>(word >> 32);
}

// Крючок для теста ABA: вызывается между чтением вершины и compare_exchange
// снятия. В рабочем коде — пустой и исчезает при компиляции.
struct NoHook {
    static void before_cas() noexcept {}
};

}  // namespace detail

// Стек номеров ячеек. Versioned = false — тот же стек без счётчика версий:
// он нужен только тесту, показывающему ABA (tests/concurrency/test_lockfree.cpp).
template <bool Versioned = true, class Hook = detail::NoHook>
class IndexStack {
public:
    // capacity — сколько ячеек может быть в стеке; номера — 0..capacity-1.
    explicit IndexStack(std::size_t capacity) : next_(std::make_unique<std::atomic<std::uint32_t>[]>(capacity)) {
        if (capacity >= detail::no_index) {
            throw std::invalid_argument("index stack is too large");
        }
    }

    // Внести ячейку index. Ячейка принадлежит вызывающему: никто другой её
    // сейчас не трогает.
    void put(std::uint32_t index) noexcept {
        // relaxed: прочитанная вершина нужна только как ожидаемое значение для
        // compare_exchange; если она устарела, compare_exchange провалится и
        // сам положит в old свежую.
        std::uint64_t old = top_.load(std::memory_order_relaxed);
        std::uint64_t desired = 0;
        do {
            // Ветка 1, каждая попытка: связать ячейку с текущей вершиной.
            // relaxed: эту запись публикует release ниже — тот, кто снимет
            // ячейку с acquire, увидит и next, и значение в арене.
            next_[index].store(detail::index_of(old), std::memory_order_relaxed);
            desired = detail::pack(index, detail::version_of(old) + (Versioned ? 1 : 0));
            // Ветка 2, успех: вершина всё ещё old — она становится нашей
            // ячейкой. release: всё, что вызывающий записал до put (значение
            // в арене, next), видно тому, кто снимет ячейку с acquire.
            //
            // Ветка 3, неудача: вершину успел сменить другой поток.
            // compare_exchange_weak уже положил в old её текущее значение —
            // перечитывать не нужно, только перевязать next и повторить. weak
            // может провалиться и ложно, без чужого вмешательства (на LL/SC
            // архитектурах), — в цикле это безвредно и дешевле strong.
        } while (!top_.compare_exchange_weak(old, desired, std::memory_order_release, std::memory_order_relaxed));
    }

    // Снять ячейку с вершины; no_index — стек пуст.
    [[nodiscard]] std::uint32_t take() noexcept {
        // acquire: если вершина — ячейка, внесённая другим потоком, нам нужен
        // её next, записанный до его release.
        std::uint64_t old = top_.load(std::memory_order_acquire);
        while (true) {
            const std::uint32_t index = detail::index_of(old);
            // Ветка 1: пусто — снимать нечего.
            if (index == detail::no_index) {
                return detail::no_index;
            }
            // next вершины. Ячейку мог уже снять и переиспользовать другой
            // поток — тогда next устарел. Память ячейки при этом жива (арена
            // не освобождается), поэтому чтение безопасно, а устаревшее
            // значение отсеет compare_exchange по версии.
            const std::uint32_t next = next_[index].load(std::memory_order_relaxed);
            Hook::before_cas();
            const std::uint64_t desired = detail::pack(next, detail::version_of(old) + (Versioned ? 1 : 0));
            // Ветка 2, успех: вершина та же — и номер, и версия. Значит, между
            // чтением и обменом её никто не трогал, и next верен. acquire на
            // успехе — по той же причине, что и при первом чтении.
            //
            // Ветка 3, неудача: вершина изменилась; old уже свежая, повторить.
            //
            // Без версии ветка 2 ошибается: вершина могла уйти и вернуться —
            // тот же номер, другая структура (ABA). Другой поток снял A и B и
            // вернул A; номер вершины снова A, и обмен поставит вершиной B,
            // которая уже не в стеке.
            if (top_.compare_exchange_weak(old, desired, std::memory_order_acquire, std::memory_order_acquire)) {
                return index;
            }
        }
    }

private:
    std::atomic<std::uint64_t> top_{detail::pack(detail::no_index, 0)};
    std::unique_ptr<std::atomic<std::uint32_t>[]> next_;
};

// Стек значений без блокировок, ограниченной ёмкости.
//
// Порядок — LIFO: последний внесённый снимается первым. Для исходящих это не
// годится: сообщения комнаты должны прийти получателю в том порядке, в каком
// их отправили. Поэтому очередь исходящих — FIFO Майкла–Скотта (ms_queue.hpp).
//
// Чем за это платим. Ячейки не освобождаются, пока жив стек: ёмкость задаётся
// при создании, и переполненный стек отказывает (push возвращает false).
// Освобождать снятые узлы по ходу работы нельзя без отдельного механизма:
// поток, прочитавший вершину, может ещё читать её next в тот момент, когда
// другой поток узел освобождает, — чтение освобождённой памяти. Hazard
// pointers (каждый поток объявляет, какие узлы он сейчас читает) или RCU
// (освобождать после того, как все потоки прошли точку покоя) решают это, но
// каждое — отдельная подсистема. В эксплуатации без них остаются два пути:
// арена фиксированного размера, как здесь, — память ограничена сверху и не
// возвращается системе; или утечка всех снятых узлов — память растёт без
// предела, и долгоживущий сервер однажды упадёт.
template <class T>
class LockFreeStack {
public:
    explicit LockFreeStack(std::size_t capacity)
        : slots_(std::make_unique<std::optional<T>[]>(capacity)), used_(capacity), free_(capacity) {
        for (std::size_t i = capacity; i > 0; --i) {
            free_.put(static_cast<std::uint32_t>(i - 1));
        }
    }

    LockFreeStack(const LockFreeStack&) = delete;
    LockFreeStack& operator=(const LockFreeStack&) = delete;

    // false — свободных ячеек нет; значение тогда не тронуто.
    [[nodiscard]] bool push(T& value) {
        const std::uint32_t slot = free_.take();
        if (slot == detail::no_index) {
            return false;
        }
        // Ячейка наша: её сняли из свободных, и до put в занятые её не видит
        // никто. Запись значения — обычная, без атомиков; её публикует release
        // в used_.put.
        slots_[slot].emplace(std::move(value));
        used_.put(slot);
        return true;
    }

    [[nodiscard]] std::optional<T> pop() {
        const std::uint32_t slot = used_.take();
        if (slot == detail::no_index) {
            return std::nullopt;
        }
        // acquire в take синхронизировался с release в put того, кто клал
        // значение: оно видно целиком.
        std::optional<T> value = std::move(slots_[slot]);
        slots_[slot].reset();
        free_.put(slot);
        return value;
    }

private:
    std::unique_ptr<std::optional<T>[]> slots_;
    IndexStack<> used_;
    IndexStack<> free_;
};

// Спин-блокировка на std::atomic_flag. Ждущий не засыпает в ядре, а крутится,
// пока флаг не освободится.
//
// Уместна, только когда секция заведомо короче кванта планирования и
// потоков не больше, чем ядер: тогда владелец освободит флаг раньше, чем
// ждущий успел бы уснуть и проснуться. Если владельца вытеснили посреди
// секции, ждущие жгут процессор впустую весь его квант — замер в
// docs/benchmarks.md. Совместима с std::lock_guard (BasicLockable).
class SpinLock {
public:
    void lock() noexcept {
        // test_and_set с acquire: удачный захват видит всё, что предыдущий
        // владелец записал до clear с release.
        while (flag_.test_and_set(std::memory_order_acquire)) {
            // Пока занято — только читать (test, relaxed), не пытаться
            // записать: test_and_set в цикле гонял бы кэш-линию флага между
            // ядрами каждой попыткой. Чтение держит её у себя в общем
            // состоянии, пока владелец не запишет clear (test-and-test-and-set).
            while (flag_.test(std::memory_order_relaxed)) {
                pause();
            }
        }
    }

    [[nodiscard]] bool try_lock() noexcept { return !flag_.test_and_set(std::memory_order_acquire); }

    // release: записи секции видны следующему владельцу.
    void unlock() noexcept { flag_.clear(std::memory_order_release); }

private:
    // Подсказка процессору «я жду в цикле»: на x86 инструкция pause снижает
    // расход энергии и не даёт конвейеру заполниться спекулятивными чтениями.
    // Уступить квант (yield) спин-блокировка не пытается — иначе это уже не
    // спин, а плохой мьютекс.
    static void pause() noexcept {
#if defined(__x86_64__) || defined(__i386__)
        __builtin_ia32_pause();
#endif
    }

    std::atomic_flag flag_;   // C++20: инициализирован сброшенным
};

}  // namespace chat
