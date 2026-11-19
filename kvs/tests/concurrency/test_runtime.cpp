// Этап 12: метрики на relaxed-счётчиках, публикация конфигурации через
// release и acquire — и что бывает без них.

#include <gtest/gtest.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <latch>
#include <string>
#include <thread>
#include <vector>

#include "kvs/published.hpp"
#include "kvs/server.hpp"

namespace {

// Объект, по которому видно недостроенность: при построении все четыре поля
// равны номеру версии. Читатель, увидевший поля разных версий или нули,
// прочёл объект раньше, чем тот был построен.
struct Version {
    std::uint64_t a = 0;
    std::uint64_t b = 0;
    std::uint64_t c = 0;
    std::uint64_t d = 0;
    explicit Version(std::uint64_t n) : a(n), b(n), c(n), d(n) {}
};

constexpr std::uint64_t versions = 20000;

// Писатель публикует versions версий подряд, читатель читает, пока писатель
// не кончит. Возвращает, сколько раз читатель увидел недостроенный объект.
template <std::memory_order Load, std::memory_order Store>
[[nodiscard]] std::uint64_t torn_reads() {
    kvs::Published<Version, Load, Store> published(Version(0));
    std::atomic<bool> done{false};
    std::uint64_t torn = 0;
    {
        std::latch start(2);
        std::jthread reader([&] {
            start.arrive_and_wait();
            while (!done.load(std::memory_order_acquire)) {
                const Version& seen = published.get();
                if (seen.a != seen.b || seen.b != seen.c || seen.c != seen.d) {
                    ++torn;
                }
            }
        });
        std::jthread writer([&] {
            start.arrive_and_wait();
            for (std::uint64_t n = 1; n <= versions; ++n) {
                published.publish(Version(n));
            }
            done.store(true, std::memory_order_release);
        });
    }
    return torn;
}

}  // namespace

TEST(Published, AcquireReleaseReadersSeeWholeVersions) {
    EXPECT_EQ((torn_reads<std::memory_order_acquire, std::memory_order_release>()), 0U);
}

// С relaxed публикация корректна только по случайности. Модель памяти C++
// разрешает читателю увидеть указатель на новый объект раньше, чем записи его
// полей: relaxed не упорядочивает их относительно записи указателя.
//
// На x86 этот тест почти наверняка покажет ноль, и это не значит, что relaxed
// здесь годится. x86 — модель TSO: процессор не переставляет запись с записью
// и чтение с чтением, поэтому записи полей уходят в память раньше записи
// указателя, а читатель читает поля после указателя. Переставить может только
// компилятор — и при relaxed он вправе, просто здесь ему это невыгодно. На ARM
// и POWER модель слабее: записи в разные строки кэша становятся видны другим
// ядрам в любом порядке, и такой тест показывает недостроенные объекты.
// release и acquire там превращаются в настоящие барьеры (dmb ish на ARMv7,
// stlr/ldar на ARMv8), а на x86 — в обычные mov: вся их цена там — запрет
// перестановок компилятору.
//
// Под ThreadSanitizer тест пропускается: TSan видит в нём гонку данных — запись
// полей и чтение полей без отношения «происходит до», — и это ровно то, что
// тест хочет показать.
TEST(Published, RelaxedMayShowHalfBuiltObjects) {
#if defined(__SANITIZE_THREAD__)
    GTEST_SKIP() << "TSan reports the relaxed publication as a data race, which is the point";
#else
    const std::uint64_t torn = torn_reads<std::memory_order_relaxed, std::memory_order_relaxed>();
    RecordProperty("torn_reads", static_cast<int>(torn));
    std::printf("relaxed publication: %llu torn reads out of %llu versions (x86 hides the reordering)\n",
                static_cast<unsigned long long>(torn), static_cast<unsigned long long>(versions));
    SUCCEED();
#endif
}

// STATS под нагрузкой: 8 потоков, у каждого свои ключи, известное число
// попаданий и промахов. Итог — точный: relaxed не теряет инкрементов.
TEST(Stats, ExactUnderEightThreads) {
    kvs::Server server;
    constexpr int threads = 8;
    constexpr int rounds = 2000;
    {
        std::vector<std::jthread> workers;
        for (int t = 0; t < threads; ++t) {
            workers.emplace_back([&server, t] {
                for (int i = 0; i < rounds; ++i) {
                    const std::string key = "k" + std::to_string(t) + ":" + std::to_string(i);
                    static_cast<void>(server.handle("GET " + key));          // промах
                    static_cast<void>(server.handle("SET " + key + " v"));
                    static_cast<void>(server.handle("GET " + key));          // попадание
                }
            });
        }
    }
    EXPECT_EQ(server.handle("STATS").text, "ops=48001 hits=16000 misses=16000 expired=0");
}

TEST(Config, GetSetAndValidation) {
    kvs::Server server;
    EXPECT_EQ(server.handle("CONFIG GET").text, "max-value=0 keys-limit=100 sweep-ms=1000");
    EXPECT_EQ(server.handle("CONFIG SET max-value 4").text, "OK");
    EXPECT_EQ(server.handle("SET k abcd").text, "OK");
    EXPECT_FALSE(server.handle("SET k abcde").ok);
    EXPECT_EQ(server.handle("GET k").text, "abcd");
    EXPECT_FALSE(server.handle("CONFIG SET colour red").ok);
    EXPECT_FALSE(server.handle("CONFIG SET keys-limit 0").ok);
    EXPECT_FALSE(server.handle("CONFIG SET keys-limit many").ok);
    // Отказ не публикует новой версии: прежняя на месте.
    EXPECT_EQ(server.handle("CONFIG GET").text, "max-value=4 keys-limit=100 sweep-ms=1000");
    EXPECT_EQ(server.handle("CONFIG SET keys-limit 1").text, "OK");
    static_cast<void>(server.handle("SET other x"));
    EXPECT_EQ(server.handle("KEYS *").text.find('\n'), std::string::npos);   // одна строка
}

// Два писателя меняют разные поля одновременно: ни одно изменение не
// потеряно. Чтение-изменение-публикация — под мьютексом писателей; один
// атомарный указатель этого бы не дал.
TEST(Config, ConcurrentSetsOfDifferentFieldsBothLand) {
    kvs::Server server;
    for (int round = 0; round < 500; ++round) {
        std::latch start(2);
        {
            std::jthread one([&] {
                start.arrive_and_wait();
                static_cast<void>(server.handle("CONFIG SET max-value " + std::to_string(round + 1)));
            });
            std::jthread two([&] {
                start.arrive_and_wait();
                static_cast<void>(server.handle("CONFIG SET keys-limit " + std::to_string(round + 1)));
            });
        }
        const std::string expected = "max-value=" + std::to_string(round + 1) +
                                     " keys-limit=" + std::to_string(round + 1) + " sweep-ms=1000";
        ASSERT_EQ(server.handle("CONFIG GET").text, expected);
    }
}
