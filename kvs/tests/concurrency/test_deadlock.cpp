// Этап 11: взаимная блокировка на двух мьютексах и как её не допустить.
//
// MSET затрагивает несколько шардов. Наивный захват — в порядке следования
// ключей — с двумя потоками и встречным порядком ключей зависает навсегда.
// Исправленный (BasicShardedStore::with_keys) — захват в порядке номеров
// шардов — не зависает никогда. Оба сценария — в дочернем процессе
// (child_process.hpp): зависание здесь — ожидаемый результат, и тест его
// проверяет, не вешая ctest.

#include <gtest/gtest.h>

#include <chrono>
#include <latch>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "child_process.hpp"
#include "kvs/commands.hpp"
#include "kvs/sharded_store.hpp"

using namespace std::chrono_literals;
using kvs::testing::Outcome;

namespace {

[[nodiscard]] kvs::ShardedStore sixteen_shards() {
    std::vector<kvs::Store> shards(16);
    return kvs::ShardedStore(std::move(shards));
}

// Два ключа в разных шардах — иначе мьютекс один, и встречного порядка нет.
[[nodiscard]] std::pair<std::string, std::string> keys_in_different_shards(const kvs::ShardedStore& store) {
    const std::string first = "key:0";
    for (int i = 1;; ++i) {
        std::string second = "key:" + std::to_string(i);
        if (store.shard_of(second) != store.shard_of(first)) {
            return {first, std::move(second)};
        }
    }
}

// Ключ в том же шарде, что и данный.
[[nodiscard]] std::string key_in_same_shard(const kvs::ShardedStore& store, std::string_view other) {
    for (int i = 0;; ++i) {
        std::string candidate = "same:" + std::to_string(i);
        if (store.shard_of(candidate) == store.shard_of(other)) {
            return candidate;
        }
    }
}

// Наивный MSET из двух ключей: захватить шард первого ключа, затем — не
// отпуская — шард второго. Так выглядел MSET до исправления (история
// коммитов, «Этап 11: наивный MSET»). latch делает встречу детерминированной:
// оба потока сначала берут свой первый шард и только потом тянутся ко
// второму, — без него дедлок случался бы лишь иногда.
void naive_mset(kvs::ShardedStore& store, std::string_view first, std::string_view second, std::latch& both_hold) {
    store.with_key(first, [&](kvs::Store& a) {
        both_hold.arrive_and_wait();
        store.with_key(second, [&](kvs::Store& b) {
            a.set(std::string(first), kvs::Value(std::string("1")));
            b.set(std::string(second), kvs::Value(std::string("1")));
        });
    });
}

}  // namespace

TEST(Deadlock, NaiveKeyOrderHangsWithOpposingOrders) {
    const Outcome outcome = kvs::testing::run_in_child(
        [] {
            kvs::ShardedStore store = sixteen_shards();
            const auto [a, b] = keys_in_different_shards(store);
            std::latch both_hold(2);
            std::jthread one([&] { naive_mset(store, a, b, both_hold); });
            std::jthread two([&] { naive_mset(store, b, a, both_hold); });
            return true;   // сюда не дойти: деструкторы jthread ждут вечно
        },
        2s);
    EXPECT_EQ(outcome, Outcome::Hung);
}

TEST(Deadlock, ShardOrderNeverHangs) {
    // Тот же встречный порядок, но через настоящий MSET — и тысячи раз
    // подряд, без latch: если бы порядок захвата зависел от порядка ключей,
    // дедлок случился бы на первых же итерациях.
    const Outcome outcome = kvs::testing::run_in_child(
        [] {
            kvs::ShardedStore store = sixteen_shards();
            const auto [a, b] = keys_in_different_shards(store);
            const std::string forward = "MSET " + a + " 1 " + b + " 1";
            const std::string backward = "MSET " + b + " 2 " + a + " 2";
            const auto hammer = [&](const std::string& line) {
                for (int i = 0; i < 5000; ++i) {
                    static_cast<void>(kvs::execute(store, line));
                }
            };
            {
                std::jthread one(hammer, std::cref(forward));
                std::jthread two(hammer, std::cref(backward));
            }
            // MSET атомарен: оба ключа записаны одной командой, значит, равны.
            return kvs::execute(store, "GET " + a).text == kvs::execute(store, "GET " + b).text;
        },
        60s);
    EXPECT_EQ(outcome, Outcome::Finished);
}

TEST(Deadlock, TwoKeysInOneShardLockItOnce) {
    // Второй захват того же std::mutex в том же потоке — неопределённое
    // поведение, на практике — вечное ожидание самого себя. with_keys
    // убирает повторы до захвата.
    const Outcome outcome = kvs::testing::run_in_child(
        [] {
            kvs::ShardedStore store = sixteen_shards();
            const std::string a = "key:0";
            const std::string b = key_in_same_shard(store, a);
            return kvs::execute(store, "MSET " + a + " 1 " + b + " 2 " + a + " 3").ok &&
                   kvs::execute(store, "GET " + a).text == "3";
        },
        10s);
    EXPECT_EQ(outcome, Outcome::Finished);
}
