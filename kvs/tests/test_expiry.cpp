// Этап 11: срок жизни ключа (EXPIRE, TTL) и сборка просроченного — без
// потоков и без реальных пауз: время двигают подставные часы.

#include <gtest/gtest.h>

#include <chrono>
#include <string>
#include <variant>
#include <vector>

#include "fake_publisher.hpp"
#include "kvs/commands.hpp"
#include "kvs/server.hpp"
#include "kvs/store.hpp"
#include "manual_clock.hpp"
#include "memory_log.hpp"

using std::chrono::seconds;
using kvs::testing::FakePublisher;
using kvs::testing::ManualClock;
using kvs::testing::MemoryLog;

namespace {

[[nodiscard]] kvs::Store store_with(const ManualClock& clock) {
    return kvs::Store(kvs::make_engine<kvs::StoreEntry<kvs::Value>>(kvs::default_engine_kind()), std::nullopt,
                      clock);
}

}  // namespace

TEST(Expiry, KeyLivesUntilItsDeadline) {
    ManualClock clock;
    kvs::Store store = store_with(clock);
    static_cast<void>(kvs::execute(store, "SET k v"));
    EXPECT_EQ(kvs::execute(store, "EXPIRE k 10").text, "1");
    clock.advance(seconds(9));
    EXPECT_TRUE(store.collect_expired().empty());
    EXPECT_EQ(kvs::execute(store, "TTL k").text, "1");
    clock.advance(seconds(1));
    EXPECT_EQ(store.collect_expired(), (std::vector<std::string>{"k"}));
    EXPECT_FALSE(store.contains("k"));
    EXPECT_EQ(store.expiring(), 0u);
}

TEST(Expiry, TtlAnswersLikeRedis) {
    ManualClock clock;
    kvs::Store store = store_with(clock);
    static_cast<void>(kvs::execute(store, "SET k v"));
    EXPECT_EQ(kvs::execute(store, "TTL k").text, "-1");      // срока нет
    EXPECT_EQ(kvs::execute(store, "TTL nope").text, "-2");   // ключа нет
    EXPECT_EQ(kvs::execute(store, "EXPIRE nope 5").text, "0");
}

TEST(Expiry, OverwriteClearsDeadlineModifyKeepsIt) {
    ManualClock clock;
    kvs::Store store = store_with(clock);
    static_cast<void>(kvs::execute(store, "SET s v"));
    static_cast<void>(kvs::execute(store, "RPUSH l a"));
    static_cast<void>(kvs::execute(store, "EXPIRE s 5"));
    static_cast<void>(kvs::execute(store, "EXPIRE l 5"));
    static_cast<void>(kvs::execute(store, "SET s again"));   // как у Redis: SET снимает срок
    static_cast<void>(kvs::execute(store, "RPUSH l b"));     // изменение на месте — нет
    clock.advance(seconds(5));
    EXPECT_EQ(store.collect_expired(), (std::vector<std::string>{"l"}));
    EXPECT_TRUE(store.contains("s"));
}

TEST(Expiry, DeleteForgetsDeadline) {
    ManualClock clock;
    kvs::Store store = store_with(clock);
    store.set("k", kvs::Value(std::string("v")));
    ASSERT_TRUE(store.expire("k", seconds(1)));
    ASSERT_TRUE(store.del("k"));
    store.set("k", kvs::Value(std::string("new")));   // новый ключ — без срока старого
    clock.advance(seconds(2));
    EXPECT_TRUE(store.collect_expired().empty());
    EXPECT_TRUE(store.contains("k"));
}

TEST(Expiry, CollectionKeepsMemoryAccountingAndLimit) {
    ManualClock clock;
    kvs::Store store = store_with(clock);
    for (int i = 0; i < 10; ++i) {
        store.set("k" + std::to_string(i), kvs::Value(std::string("v")));
        ASSERT_TRUE(store.expire("k" + std::to_string(i), seconds(i)));
    }
    clock.advance(seconds(4));
    EXPECT_EQ(store.collect_expired(2).size(), 2u);   // не больше limit за вызов
    EXPECT_EQ(store.collect_expired().size(), 3u);
    EXPECT_EQ(store.size(), 5u);
    EXPECT_EQ(store.used_bytes(), 5u * 3u);
}

TEST(Expiry, ExpiredKeyGivesKeyExpiredNotKeyDeleted) {
    ManualClock clock;
    kvs::Store store = store_with(clock);
    store.set("k", kvs::Value(std::string("v")));
    ASSERT_TRUE(store.expire("k", seconds(1)));
    store.record_events(true);
    clock.advance(seconds(1));
    static_cast<void>(store.collect_expired());
    const std::vector<kvs::DomainEvent> events = store.take_events();
    ASSERT_EQ(events.size(), 1u);
    EXPECT_EQ(std::get<kvs::KeyExpired>(events[0]).key, "k");
}

TEST(Expiry, ServerSweepJournalsDeleteAndPublishes) {
    ManualClock clock;
    const MemoryLog journal;
    FakePublisher publisher;
    kvs::Server server(store_with(clock), journal.sink(), nullptr, publisher.port());
    ASSERT_TRUE(server.handle("SET \"two words\" v").ok);
    ASSERT_TRUE(server.handle("SET plain v").ok);
    ASSERT_TRUE(server.handle("EXPIRE \"two words\" 1").ok);
    ASSERT_TRUE(server.handle("EXPIRE plain 1").ok);
    publisher.clear();
    clock.advance(seconds(1));
    EXPECT_EQ(server.sweep(), 2u);
    const std::vector<std::string> records = journal.records();
    ASSERT_EQ(records.size(), 6u);
    // Сроки лежат по ключам, и сборка идёт в порядке ключей.
    EXPECT_EQ(records[4], "DEL plain");
    EXPECT_EQ(records[5], "DEL \"two words\"");   // ключ с пробелом — в кавычках, лексер прочтёт
    ASSERT_EQ(publisher.events().size(), 2u);
    EXPECT_TRUE(std::holds_alternative<kvs::KeyExpired>(publisher.events()[0]));

    // Журнал воспроизводится: ключи, удалённые сборкой, после перезапуска
    // не воскресают.
    const kvs::Server restarted(kvs::Store(), nullptr, &journal);
    EXPECT_EQ(restarted.store().size(), 0u);
}

TEST(Expiry, CompactionReportsThroughFuture) {
    ManualClock clock;
    kvs::Server server(store_with(clock));
    ASSERT_TRUE(server.handle("SET a 1").ok);
    ASSERT_TRUE(server.handle("EXPIRE a 1").ok);
    EXPECT_EQ(server.handle("COMPACTION").text, "no compaction yet");
    clock.advance(seconds(1));
    std::future<std::optional<std::size_t>> done = server.compact();
    ASSERT_TRUE(done.valid());
    EXPECT_EQ(done.get(), 1u);
    // Статус обновляется в том же потоке до того, как значение отдано.
    EXPECT_EQ(server.handle("COMPACTION").text, "last compaction removed 1 keys");
    EXPECT_FALSE(server.store().contains("a"));
}
