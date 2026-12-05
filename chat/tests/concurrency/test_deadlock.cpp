// Этап 11: взаимная блокировка на двух мьютексах и как её не допустить.
//
// Рассылка в несколько комнат затрагивает несколько шардов. Наивный захват —
// в порядке перечисления комнат — с двумя потоками и встречным порядком
// комнат зависает навсегда. Исправленный (BasicShardedChat::with_rooms) —
// захват в порядке номеров шардов — не зависает никогда. Оба сценария — в
// дочернем процессе (child_process.hpp): зависание здесь — ожидаемый
// результат, и тест его проверяет, не вешая ctest.

#include <gtest/gtest.h>

#include <chrono>
#include <latch>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "chat/server.hpp"
#include "chat/sharded_chat.hpp"
#include "child_process.hpp"

using namespace std::chrono_literals;
using chat::testing::Outcome;

namespace {

[[nodiscard]] std::vector<chat::ChatStore> sixteen() {
    std::vector<chat::ChatStore> shards;
    for (int i = 0; i < 16; ++i) {
        shards.emplace_back();
    }
    return shards;
}

// Две комнаты в разных шардах — иначе мьютекс один и встречного порядка нет.
[[nodiscard]] std::pair<std::string, std::string> rooms_in_different_shards(const chat::ShardedChat& chat) {
    const std::string first = "#room0";
    for (int i = 1;; ++i) {
        std::string second = "#room" + std::to_string(i);
        if (chat.shard_of(second) != chat.shard_of(first)) {
            return {first, std::move(second)};
        }
    }
}

[[nodiscard]] std::string room_in_same_shard(const chat::ShardedChat& chat, std::string_view other) {
    for (int i = 0;; ++i) {
        std::string candidate = "#same" + std::to_string(i);
        if (chat.shard_of(candidate) == chat.shard_of(other)) {
            return candidate;
        }
    }
}

// Наивная рассылка в две комнаты: захватить шард первой, затем — не
// отпуская — шард второй, в том порядке, в каком комнаты перечислены в
// команде. Так пишется рассылка, если о порядке не думать: /msg #a,#b и
// /msg #b,#a из двух потоков ждут друг друга вечно. latch делает встречу
// детерминированной: оба потока сначала держат свой первый шард и только
// потом тянутся ко второму.
void naive_broadcast(chat::ShardedChat& chat, std::string_view first, std::string_view second, std::latch& both_hold) {
    chat.with_room(first, [&](chat::ChatStore&) {
        both_hold.arrive_and_wait();
        chat.with_room(second, [&](chat::ChatStore&) {});
    });
}

}  // namespace

TEST(Deadlock, NaiveRoomOrderHangsWithOpposingOrders) {
    const Outcome outcome = chat::testing::run_in_child(
        [] {
            chat::ShardedChat chat(sixteen(), chat::ChatStore());
            const auto [a, b] = rooms_in_different_shards(chat);
            std::latch both_hold(2);
            std::jthread one([&] { naive_broadcast(chat, a, b, both_hold); });
            std::jthread two([&] { naive_broadcast(chat, b, a, both_hold); });
            return true;   // сюда не дойти: деструкторы jthread ждут вечно
        },
        2s);
    EXPECT_EQ(outcome, Outcome::Hung);
}

TEST(Deadlock, ShardOrderNeverHangs) {
    // Тот же встречный порядок через настоящую /msg — тысячи раз подряд, без
    // latch: если бы порядок захвата зависел от порядка комнат, дедлок
    // случился бы на первых же итерациях.
    const Outcome outcome = chat::testing::run_in_child(
        [] {
            chat::Server server(sixteen(), chat::ChatStore());
            const auto [a, b] = rooms_in_different_shards(server.chat());
            chat::Session alice = server.login("alice");
            chat::Session bob = server.login("bob");
            for (chat::Session* who : {&alice, &bob}) {
                static_cast<void>(server.handle(*who, "/join " + a));
                static_cast<void>(server.handle(*who, "/join " + b));
            }
            const auto hammer = [&](chat::Session& who, const std::string& line) {
                for (int i = 0; i < 3000; ++i) {
                    static_cast<void>(server.handle(who, line));
                }
            };
            {
                std::jthread one(hammer, std::ref(alice), "/msg " + a + "," + b + " forward");
                std::jthread two(hammer, std::ref(bob), "/msg " + b + "," + a + " backward");
            }
            // Рассылка атомарна: в обеих комнатах одинаковое число сообщений.
            return server.chat().history_size(a) == server.chat().history_size(b);
        },
        60s);
    EXPECT_EQ(outcome, Outcome::Finished);
}

TEST(Deadlock, TwoRoomsInOneShardLockItOnce) {
    // Второй захват того же std::mutex в том же потоке — неопределённое
    // поведение, на практике — вечное ожидание самого себя. scoped_lock(m, m)
    // — та же ошибка. with_rooms убирает повторы до захвата.
    const Outcome outcome = chat::testing::run_in_child(
        [] {
            chat::Server server(sixteen(), chat::ChatStore());
            const std::string a = "#room0";
            const std::string b = room_in_same_shard(server.chat(), a);
            chat::Session alice = server.login("alice");
            static_cast<void>(server.handle(alice, "/join " + a));
            static_cast<void>(server.handle(alice, "/join " + b));
            return server.handle(alice, "/msg " + a + "," + b + " both").ok;
        },
        10s);
    EXPECT_EQ(outcome, Outcome::Finished);
}
