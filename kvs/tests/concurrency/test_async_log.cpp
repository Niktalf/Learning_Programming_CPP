// Этап 11: журнал в своём потоке (Active Object). Записи из многих потоков
// доходят все и в порядке постановки; остановка дописывает очередь.

#include <gtest/gtest.h>

#include <format>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "kvs/async_log.hpp"
#include "memory_log.hpp"

using kvs::testing::MemoryLog;

TEST(AsyncLog, FlushWaitsForEverythingAppended) {
    const MemoryLog inner;
    kvs::AsyncLogSink log(inner.sink());
    for (int i = 0; i < 1000; ++i) {
        log.append(std::format("SET k {}", i));
    }
    log.flush();
    const std::vector<std::string> records = inner.records();
    ASSERT_EQ(records.size(), 1000u);
    EXPECT_EQ(records.front(), "SET k 0");
    EXPECT_EQ(records.back(), "SET k 999");   // порядок постановки сохранён
}

TEST(AsyncLog, DestructorWritesWhatIsQueued) {
    const MemoryLog inner;
    {
        kvs::AsyncLogSink log(inner.sink());
        for (int i = 0; i < 500; ++i) {
            log.append("SET a 1");
        }
    }
    EXPECT_EQ(inner.records().size(), 500u);
}

TEST(AsyncLog, ManyWritersNoneLost) {
    // Поставщики пишут сами по себе; журнал не обязан знать порядок между
    // ними, но ни одна запись не теряется. Порядок одного ключа держит
    // замок шарда в Server, а не журнал.
    const MemoryLog inner;
    kvs::AsyncLogSink log(inner.sink());
    {
        std::vector<std::jthread> writers;
        for (int t = 0; t < 4; ++t) {
            writers.emplace_back([&log, t] {
                for (int i = 0; i < 1000; ++i) {
                    log.append(std::format("SET k{} {}", t, i));
                }
            });
        }
    }
    log.flush();
    EXPECT_EQ(inner.records().size(), 4000u);
}

namespace {

class BrokenSink final : public kvs::ILogSink {
public:
    void append(std::string_view) override { throw std::runtime_error("disk full"); }
};

}  // namespace

TEST(AsyncLog, WriteFailuresAreCountedNotThrown) {
    kvs::AsyncLogSink log(std::make_unique<BrokenSink>());
    log.append("SET a 1");
    log.append("SET b 2");
    log.flush();
    EXPECT_EQ(log.failures(), 2u);
}
