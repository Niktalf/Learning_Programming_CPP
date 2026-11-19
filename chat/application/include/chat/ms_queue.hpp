#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <utility>

#include "chat/lockfree.hpp"

namespace chat {

// Звёздочка этапа 12: очередь Майкла–Скотта (1996) — FIFO без блокировок,
// много производителей и много потребителей. В сервере она — очередь
// исходящих: производители — потоки команд, рассылающие /msg, потребитель
// один — поток доставки (Server::start_delivery).
//
// Односвязный список с фиктивным первым узлом. head — фиктивный узел, первое
// значение — в его next; tail — последний узел или отстаёт от него на один.
// Узлы — ячейки арены, как у LockFreeStack: номер и версия в одном слове, и
// у head, и у tail, и у next каждого узла. Свободные ячейки — IndexStack.
//
// Взаимопомощь. Постановка — два шага: привязать узел к next последнего
// (точка линеаризации) и передвинуть tail. Между ними tail отстаёт. Поток,
// который это видит, — будь то другой ставящий или снимающий, — сам двигает
// tail вперёд и только потом продолжает своё. Без этого поток, остановленный
// планировщиком между двумя шагами, держал бы всех: остальные видели бы
// tail->next != null и ждали бы, пока он проснётся и передвинет tail, —
// то есть это была бы блокировка, только сделанная из атомиков. С
// взаимопомощью чужая незавершённая операция не мешает: её доводят до конца
// и идут дальше. Это и делает очередь неблокирующей (lock-free): за конечное
// число шагов какой-то поток обязательно продвигается, что бы ни случилось с
// остальными.
template <class T>
class MSQueue {
public:
    explicit MSQueue(std::size_t capacity)
        : nodes_(std::make_unique<Node[]>(capacity + 1)), free_(capacity + 1) {
        for (std::size_t i = capacity + 1; i > 1; --i) {
            free_.put(static_cast<std::uint32_t>(i - 1));
        }
        // Ячейка 0 — первый фиктивный узел. Значения у него нет и забирать
        // нечего: одно из двух событий освобождения уже случилось.
        nodes_[0].retired.store(1, std::memory_order_relaxed);
        head_.store(detail::pack(0, 0), std::memory_order_relaxed);
        tail_.store(detail::pack(0, 0), std::memory_order_relaxed);
    }

    MSQueue(const MSQueue&) = delete;
    MSQueue& operator=(const MSQueue&) = delete;

    // false — свободных ячеек нет; значение не тронуто.
    [[nodiscard]] bool push(T& value) {
        const std::uint32_t index = free_.take();
        if (index == detail::no_index) {
            return false;
        }
        Node& node = nodes_[index];
        node.value.emplace(std::move(value));
        // Узел наш, до привязки его никто не видит: next — «конец», версия
        // растёт, чтобы старое слово next этой ячейки не совпало с новым.
        const std::uint64_t was = node.next.load(std::memory_order_relaxed);
        node.next.store(detail::pack(detail::no_index, detail::version_of(was) + 1), std::memory_order_relaxed);

        while (true) {
            std::uint64_t tail = tail_.load(std::memory_order_acquire);
            std::uint64_t next = nodes_[detail::index_of(tail)].next.load(std::memory_order_acquire);
            // Ветка 1: tail сменился, пока читали next, — снимок
            // несогласован, начать заново.
            if (tail != tail_.load(std::memory_order_acquire)) {
                continue;
            }
            if (detail::index_of(next) == detail::no_index) {
                // Ветка 2: tail — действительно последний. Привязать наш узел.
                // release: значение в узле видно тому, кто прочтёт этот next с
                // acquire. Успех — точка линеаризации постановки.
                if (nodes_[detail::index_of(tail)].next.compare_exchange_weak(
                        next, detail::pack(index, detail::version_of(next) + 1), std::memory_order_release,
                        std::memory_order_relaxed)) {
                    // Второй шаг — передвинуть tail. Неудача не страшна: значит,
                    // его уже передвинул помогающий.
                    tail_.compare_exchange_strong(tail, detail::pack(index, detail::version_of(tail) + 1),
                                                  std::memory_order_release, std::memory_order_relaxed);
                    return true;
                }
                // Неудача: кто-то привязал свой узел раньше — повторить.
            } else {
                // Ветка 3: tail отстаёт — чужая постановка не завершена.
                // Помочь: передвинуть tail на next и повторить свою.
                tail_.compare_exchange_strong(tail, detail::pack(detail::index_of(next), detail::version_of(tail) + 1),
                                              std::memory_order_release, std::memory_order_relaxed);
            }
        }
    }

    [[nodiscard]] std::optional<T> pop() {
        while (true) {
            std::uint64_t head = head_.load(std::memory_order_acquire);
            std::uint64_t tail = tail_.load(std::memory_order_acquire);
            const std::uint64_t next = nodes_[detail::index_of(head)].next.load(std::memory_order_acquire);
            // Ветка 1: head сменился, пока читали, — начать заново.
            if (head != head_.load(std::memory_order_acquire)) {
                continue;
            }
            if (detail::index_of(head) == detail::index_of(tail)) {
                // Ветка 2: очередь пуста — за фиктивным узлом ничего.
                if (detail::index_of(next) == detail::no_index) {
                    return std::nullopt;
                }
                // Ветка 3: head == tail, но next есть — tail отстаёт. Помочь
                // чужой постановке и повторить: снимать узел, на который
                // ещё указывает tail, нельзя.
                tail_.compare_exchange_strong(tail, detail::pack(detail::index_of(next), detail::version_of(tail) + 1),
                                              std::memory_order_release, std::memory_order_relaxed);
                continue;
            }
            // Ветка 4: снять. next становится новым фиктивным узлом, а его
            // значение — нашим. Версия head отсекает ABA: head мог уйти и
            // вернуться на ту же ячейку, уже переиспользованную.
            if (head_.compare_exchange_weak(head, detail::pack(detail::index_of(next), detail::version_of(head) + 1),
                                            std::memory_order_acquire, std::memory_order_relaxed)) {
                // Выиграли: прочие снимающие увидят новый head и сюда не
                // придут. Значение next — наше, но забираем мы его уже после
                // обмена, и за это время next мог перестать быть фиктивным:
                // другой поток снимает следующий узел и проходит через next.
                // Освободи он next сразу — ставящий возьмёт ячейку и запишет в
                // неё новое значение, пока мы забираем старое: мы получим
                // чужое значение, а своё потеряем. Так и было в первой версии
                // (тест MSQueue.ManyProducersManyConsumersKeepPerProducerOrder
                // терял значения на двух ядрах).
                //
                // Поэтому узел освобождается после двух событий: значение
                // забрано (retire ниже, от нас) и head прошёл через узел
                // (retire прежнего фиктивного, от того, кто снял следующий).
                // Кто из двух придёт вторым, тот и вернёт ячейку в свободные.
                // Никто никого не ждёт — очередь остаётся без блокировок.
                const std::uint32_t taken_index = detail::index_of(next);
                std::optional<T> value = std::move(nodes_[taken_index].value);
                nodes_[taken_index].value.reset();
                retire(taken_index);              // значение забрано
                retire(detail::index_of(head));   // head прошёл через прежний фиктивный
                return value;
            }
        }
    }

private:
    struct Node {
        std::optional<T> value;
        std::atomic<std::uint64_t> next{detail::pack(detail::no_index, 0)};
        // Сколько из двух событий освобождения уже случилось (см. pop).
        std::atomic<std::uint8_t> retired{0};
    };

    // Одно из двух событий освобождения узла. acq_rel: второй пришедший
    // видит всё, что сделал первый (забранное значение, прочитанный next), до
    // того как ячейку возьмёт ставящий.
    void retire(std::uint32_t index) noexcept {
        Node& node = nodes_[index];
        if (node.retired.fetch_add(1, std::memory_order_acq_rel) == 1) {
            // Узел наш: ни очередь, ни снимающие его больше не видят.
            node.retired.store(0, std::memory_order_relaxed);
            free_.put(index);   // release в put публикует и сброс счётчика
        }
    }

    std::unique_ptr<Node[]> nodes_;
    IndexStack<> free_;
    std::atomic<std::uint64_t> head_;
    std::atomic<std::uint64_t> tail_;
};

}  // namespace chat
