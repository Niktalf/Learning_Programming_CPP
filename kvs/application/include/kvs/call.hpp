#pragma once

#include <array>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

#include "kvs/registry.hpp"
#include "kvs/runtime.hpp"
#include "kvs/sharded_store.hpp"
#include "kvs/store.hpp"

namespace kvs {

// Этап 11: что сделать под замком шарда, когда команда изменения удалась.
// Реализует Server: записать команду в журнал и отдать издателю события
// шарда. Под замком — потому что порядок важен: две записи одного ключа
// должны лечь в журнал и в поток событий в том же порядке, в каком
// изменили хранилище, а этот порядок задаёт только замок шарда. Отпусти
// замок до журнала — и SET k 2 из второго потока может опередить SET k 1
// первого: в памяти 2, после восстановления из журнала 1.
//
// Поэтому реализация обязана быть короткой и только в памяти: журнал за
// ней — очередь Active Object (AsyncLogSink), издатель — очередь клиента
// брокера. Ни файла, ни сети под замком шарда (docs/concurrency.md).
class CommitHook {
public:
    virtual ~CommitHook() = default;
    // record — текст команды для журнала; shards — шарды, которые команда
    // держит захваченными.
    virtual void committed(std::string_view record, std::span<Store* const> shards) = 0;

protected:
    CommitHook() = default;
    CommitHook(const CommitHook&) = default;
    CommitHook& operator=(const CommitHook&) = default;
};

// Административные операции сервера, нужные командам (COMPACT). Реализует
// Server; при восстановлении из журнала их нет.
class AdminPort {
public:
    virtual ~AdminPort() = default;
    // false — уплотнение уже идёт, вторая не запускается (Balking).
    virtual bool start_compaction() = 0;
    [[nodiscard]] virtual std::string compaction_status() = 0;

protected:
    AdminPort() = default;
    AdminPort(const AdminPort&) = default;
    AdminPort& operator=(const AdminPort&) = default;
};

// Контекст команды этапа 11 — то, что реестр передаёт обработчику первым
// параметром вместо Store&. До этапа 11 обработчик получал всё хранилище;
// теперь хранилище — набор шардов, и обработчик получает доступ к нужному
// шарду только через on_key или on_keys — под его замком.
class Call {
public:
    // Этап 12: runtime — метрики и конфигурация сервера; без сервера
    // (восстановление из журнала, execute в тестах) — пусто.
    Call(ShardedStore& store, std::string_view text, bool writes, CommitHook* hook = nullptr,
         AdminPort* admin = nullptr, Runtime* runtime = nullptr) noexcept
        : store_(&store), text_(text), writes_(writes), hook_(hook), admin_(admin), runtime_(runtime) {}

    // Команда с одним ключом: захватить его шард, выполнить fn(шард) и, если
    // это удавшееся изменение, зафиксировать его под тем же замком.
    template <class F>
    Response on_key(std::string_view key, F&& fn) {
        return store_->with_key(key, [&](Store& shard) {
            Response response = std::forward<F>(fn)(shard);
            if (writes_ && hook_ != nullptr) {
                const std::array<Store*, 1> shards{&shard};
                hook_->committed(text_, shards);
            }
            return response;
        });
    }

    // Команда с несколькими ключами: все их шарды — в порядке номеров
    // (BasicShardedStore::with_keys).
    template <class F>
    Response on_keys(std::span<const std::string_view> keys, F&& fn) {
        return store_->with_keys(keys, [&](ShardedStore::Locked& locked) {
            Response response = std::forward<F>(fn)(locked);
            if (writes_ && hook_ != nullptr) {
                std::vector<Store*> shards;
                shards.reserve(locked.indices().size());
                for (const std::size_t index : locked.indices()) {
                    shards.push_back(&locked.shard(index));
                }
                hook_->committed(text_, shards);
            }
            return response;
        });
    }

    // Всё хранилище — для команд, которые обходят шарды по одному (KEYS,
    // SCAN, MEMORY). Изменять через него нельзя: журнал и события идут
    // только через on_key и on_keys.
    [[nodiscard]] const ShardedStore& store() const noexcept { return *store_; }
    [[nodiscard]] ShardedStore& shards() noexcept { return *store_; }

    [[nodiscard]] AdminPort* admin() const noexcept { return admin_; }
    [[nodiscard]] Runtime* runtime() const noexcept { return runtime_; }

    // Текущая конфигурация: без сервера — значения по умолчанию.
    [[nodiscard]] const RuntimeConfig& config() const noexcept {
        static const RuntimeConfig defaults;
        return runtime_ != nullptr ? runtime_->config.get() : defaults;
    }

private:
    ShardedStore* store_;
    std::string_view text_;
    bool writes_;
    CommitHook* hook_;
    AdminPort* admin_;
    Runtime* runtime_;
};

}  // namespace kvs
