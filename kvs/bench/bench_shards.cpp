// Этап 11: пропускная способность хранилища в зависимости от числа потоков.
//
//   ./build-release/kvs_bench_shards
//
// Три устройства одного и того же хранилища:
//   - global: один шард, то есть всё хранилище под одним мьютексом;
//   - shards: 16 шардов, у каждого std::mutex — так работает сервер;
//   - shared: 16 шардов, у каждого std::shared_mutex — звёздочка этапа.
// Два профиля нагрузки:
//   - reads95: 95 % чтений (GET), 5 % записей (SET) — типичный кэш;
//   - writes: только записи.
// Каждый поток делает одинаковое число операций над случайными ключами из
// 100000 заранее записанных; меряется общее время, ответ — миллионы
// операций в секунду. Хранилище — напрямую, без лексера и реестра: меряется
// синхронизация, а не разбор команд.
//
// Результаты, график и доля последовательной части по Амдалу —
// docs/benchmarks.md.

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <mutex>
#include <print>
#include <random>
#include <shared_mutex>
#include <string>
#include <thread>
#include <vector>

#include "kvs/engines.hpp"
#include "kvs/sharded_store.hpp"

namespace {

constexpr std::size_t key_count = 100000;
constexpr std::size_t operations_per_thread = 400000;

const std::vector<std::string>& keys() {
    static const std::vector<std::string> all = [] {
        std::vector<std::string> made;
        made.reserve(key_count);
        for (std::size_t i = 0; i < key_count; ++i) {
            made.push_back("user:profile:" + std::to_string(1000000 + i));
        }
        return made;
    }();
    return all;
}

template <class Mutex>
[[nodiscard]] kvs::BasicShardedStore<kvs::Value, Mutex> filled(std::size_t shards) {
    std::vector<kvs::Store> stores;
    for (std::size_t i = 0; i < shards; ++i) {
        stores.emplace_back(kvs::make_engine<kvs::StoreEntry<kvs::Value>>(kvs::EngineKind::Std));
    }
    kvs::BasicShardedStore<kvs::Value, Mutex> store(std::move(stores));
    for (const std::string& key : keys()) {
        store.with_key(key, [&](kvs::Store& shard) { shard.set(key, kvs::Value(std::string("0123456789abcdef"))); });
    }
    return store;
}

// Миллионы операций в секунду при threads потоках. percent_reads — доля
// чтений в процентах.
template <class Mutex>
[[nodiscard]] double run(kvs::BasicShardedStore<kvs::Value, Mutex>& store, unsigned threads, int percent_reads) {
    const auto started = std::chrono::steady_clock::now();
    {
        std::vector<std::jthread> workers;
        for (unsigned t = 0; t < threads; ++t) {
            workers.emplace_back([&store, t, percent_reads] {
                std::mt19937_64 random(20261118 + t);
                std::uniform_int_distribution<std::size_t> pick(0, key_count - 1);
                std::uniform_int_distribution<int> percent(0, 99);
                std::size_t seen = 0;
                for (std::size_t i = 0; i < operations_per_thread; ++i) {
                    const std::string& key = keys()[pick(random)];
                    if (percent(random) < percent_reads) {
                        seen += store.with_key_shared(key, [&](const kvs::Store& shard) {
                            const auto value = shard.lookup(key);
                            return value ? value->get().size() : 0;
                        });
                    } else {
                        store.with_key(key, [&](kvs::Store& shard) {
                            shard.set(key, kvs::Value(std::string("fedcba9876543210")));
                        });
                    }
                }
                if (seen == 1) {
                    std::println("");   // не дать компилятору выбросить чтения
                }
            });
        }
    }
    const std::chrono::duration<double> spent = std::chrono::steady_clock::now() - started;
    return static_cast<double>(operations_per_thread) * threads / spent.count() / 1e6;
}

template <class Mutex>
void row(const char* name, std::size_t shards, int percent_reads) {
    auto store = filled<Mutex>(shards);
    std::print("| {:<7} | {:<7} |", name, percent_reads == 100 ? "reads" : percent_reads == 0 ? "writes" : "reads95");
    for (const unsigned threads : {1U, 2U, 4U, 8U}) {
        std::print(" {:>6.2f} |", run(store, threads, percent_reads));
    }
    std::println("");
}

}  // namespace

int main() {
    std::println("hardware threads: {}", std::thread::hardware_concurrency());
    std::println("Mops/s, {} operations per thread, {} keys", operations_per_thread, key_count);
    std::println("| store   | profile | 1      | 2      | 4      | 8      |");
    std::println("|---------|---------|--------|--------|--------|--------|");
    for (const int profile : {95, 0}) {
        row<std::mutex>("global", 1, profile);
        row<std::mutex>("shards", 16, profile);
        row<std::shared_mutex>("shared", 16, profile);
    }
}
