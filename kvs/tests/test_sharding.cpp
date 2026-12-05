// Этап 11: команды поверх шестнадцати шардов. Однопоточно: здесь проверяется
// не синхронизация (она — в kvs_concurrency_tests), а то, что команды,
// которые раньше видели одно хранилище, верно собирают ответ из многих.

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#include "kvs/commands.hpp"
#include "kvs/sharded_store.hpp"

namespace {

[[nodiscard]] kvs::ShardedStore shards(std::size_t count, std::optional<std::size_t> limit = std::nullopt) {
    std::vector<kvs::Store> parts;
    for (std::size_t i = 0; i < count; ++i) {
        parts.push_back(limit ? kvs::Store(*limit) : kvs::Store());
    }
    return kvs::ShardedStore(std::move(parts));
}

[[nodiscard]] std::string run(kvs::ShardedStore& store, const std::string& line) {
    return kvs::execute(store, line).text;
}

[[nodiscard]] std::vector<std::string> lines(const std::string& text) {
    std::vector<std::string> out;
    std::istringstream in(text);
    for (std::string line; std::getline(in, line);) {
        out.push_back(line);
    }
    return out;
}

void fill(kvs::ShardedStore& store, int count) {
    for (int i = 0; i < count; ++i) {
        static_cast<void>(run(store, "SET key:" + std::to_string(i) + " v"));
    }
}

}  // namespace

TEST(Sharding, KeysSpreadOverAllShards) {
    kvs::ShardedStore store = shards(16);
    std::vector<int> per_shard(16, 0);
    for (int i = 0; i < 16000; ++i) {
        ++per_shard[store.shard_of("user:" + std::to_string(i))];
    }
    // В среднем по 1000; перекос больше чем в полтора раза значил бы, что
    // хеш перемешан плохо.
    for (const int count : per_shard) {
        EXPECT_GT(count, 650);
        EXPECT_LT(count, 1350);
    }
}

TEST(Sharding, ScanVisitsEveryKeyExactlyOnce) {
    kvs::ShardedStore store = shards(16);
    fill(store, 500);
    std::multiset<std::string> seen;
    std::size_t cursor = 0;
    do {
        const std::vector<std::string> page = lines(run(store, "SCAN " + std::to_string(cursor) + " * 7"));
        cursor = std::stoull(page.front());
        seen.insert(page.begin() + 1, page.end());
    } while (cursor != 0);
    EXPECT_EQ(seen.size(), 500u);
    EXPECT_EQ(std::set<std::string>(seen.begin(), seen.end()).size(), 500u);
}

TEST(Sharding, KeysRangeIsOrderedAcrossShards) {
    kvs::ShardedStore store = shards(16);
    fill(store, 200);
    const std::vector<std::string> found = lines(run(store, "KEYSRANGE key:1 key:2 1000"));
    EXPECT_TRUE(std::ranges::is_sorted(found));
    EXPECT_EQ(found.size(), 112u);   // key:1, key:10–19, key:100–199, key:2
    const std::vector<std::string> first = lines(run(store, "KEYSRANGE key:1 key:2 5"));
    EXPECT_EQ(first, (std::vector<std::string>{"key:1", "key:10", "key:100", "key:101", "key:102"}));
}

TEST(Sharding, KeysHonoursLimitAcrossShards) {
    kvs::ShardedStore store = shards(16);
    fill(store, 100);
    EXPECT_EQ(lines(run(store, "KEYS key:* 10")).size(), 10u);
    EXPECT_EQ(lines(run(store, "KEYS * 1000")).size(), 100u);
    EXPECT_EQ(run(store, "EXISTS key:1 key:2 nothing"), "2");
}

TEST(Sharding, MemorySumsTheShards) {
    kvs::ShardedStore store = shards(4, 100);
    static_cast<void>(run(store, "SET a 12345"));
    static_cast<void>(run(store, "SET bb 1"));
    EXPECT_EQ(run(store, "MEMORY"), "used 9 bytes, limit 400 bytes");
}

TEST(Sharding, MsetAcrossShardsIsAllOrNothing) {
    // У каждого шарда своя доля предела. Вторая пара не влезает в долю
    // своего шарда — не записана ни одна, в каком бы шарде она ни была.
    kvs::ShardedStore store = shards(16, 32);
    const std::string big(40, 'x');
    std::string first = "a";
    std::string second;
    for (int i = 0;; ++i) {
        second = "b" + std::to_string(i);
        if (store.shard_of(second) != store.shard_of(first)) {
            break;
        }
    }
    // execute — без границы handle: отказ приходит исключением.
    EXPECT_ANY_THROW(static_cast<void>(kvs::execute(store, "MSET " + first + " small " + second + " " + big)));
    EXPECT_EQ(store.size(), 0u);
    EXPECT_TRUE(kvs::execute(store, "MSET " + first + " small " + second + " fits").ok);
    EXPECT_EQ(store.size(), 2u);
}

TEST(Sharding, MsetLastValueWinsInsideOneShard) {
    kvs::ShardedStore store = shards(16);
    EXPECT_TRUE(kvs::execute(store, "MSET k 1 other 2 k 3").ok);
    EXPECT_EQ(run(store, "GET k"), "3");
}

TEST(Sharding, OneShardBehavesLikeOneStore) {
    // Один шард — базовая линия: всё хранилище под одним мьютексом. Курсор
    // SCAN тогда совпадает с курсором прошлых этапов.
    kvs::ShardedStore store = shards(1);
    fill(store, 3);
    const std::vector<std::string> page = lines(run(store, "SCAN 0 * 100"));
    EXPECT_EQ(page.front(), "0");
    EXPECT_EQ(page.size(), 4u);
}
