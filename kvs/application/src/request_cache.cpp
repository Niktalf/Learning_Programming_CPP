#include "kvs/request_cache.hpp"

#include <memory>
#include <mutex>
#include <string>

namespace kvs {

std::shared_ptr<const Request> RequestCache::get(const std::string& text) {
    {
        const std::lock_guard lock(mutex_);
        // lock() атомарно проверяет, жив ли объект, и если жив — продлевает
        // ему жизнь новым shared_ptr. Проверка expired() с последующим
        // lock() была бы гонкой: между ними объект мог бы умереть в другом
        // потоке.
        if (const auto it = entries_.find(text); it != entries_.end()) {
            if (std::shared_ptr<const Request> alive = it->second.lock()) {
                ++hits_;
                return alive;
            }
        }
    }

    // Этап 11: разбор — вне замка. Строить запрос под мьютексом значило бы
    // заставить все потоки ждать лексера и реестра одного из них; цена —
    // изредка лишний разбор, если два потока принесли одну строку разом.
    //
    // make_shared: объект и контрольный блок — одна аллокация. Обратная
    // сторона: деструктор запроса вызывается, как только умер последний
    // shared_ptr, но сам блок памяти освобождается, только когда умрёт и
    // последний weak_ptr — то есть когда запись удалит purge. Ещё одна
    // причина, по которой purge обязателен.
    auto created = std::make_shared<const Request>(text);
    const std::lock_guard lock(mutex_);
    if (entries_.size() >= purge_threshold_) {
        purge_locked();
    }
    entries_.insert_or_assign(text, created);
    return created;
}

std::size_t RequestCache::purge() {
    const std::lock_guard lock(mutex_);
    return purge_locked();
}

// Этап 8: удаление по условию — std::erase_if из C++20 вместо цикла с
// it = erase(it). Для ассоциативных контейнеров erase-remove неприменим:
// remove_if переставляет элементы, а ключи std::map переставлять нельзя;
// erase_if делает правильное для каждого контейнера и возвращает, сколько
// удалено.
std::size_t RequestCache::purge_locked() {
    return std::erase_if(entries_, [](const auto& entry) { return entry.second.expired(); });
}

}  // namespace kvs
