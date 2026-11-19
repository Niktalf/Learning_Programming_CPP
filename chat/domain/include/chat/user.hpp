#pragma once

#include <atomic>
#include <chrono>
#include <mutex>
#include <string>
#include <utility>

namespace chat {

// Пользователь чата. Этап 4: объект, а не строка. Им владеет реестр
// пользователей в хранилище (shared_ptr), комнаты на него только смотрят
// (weak_ptr). На этапе 15 владельцем станет сетевая сессия: отключился
// клиент — объект исчез, и ни одна комната не держит его по ошибке.
class User {
public:
    explicit User(std::string nick) noexcept : nick_(std::move(nick)) {}

    // Пользователь — сущность с идентичностью: две копии одного пользователя
    // были бы двумя разными людьми с одним ником. Копирование запрещено.
    User(const User&) = delete;
    User& operator=(const User&) = delete;

    // Этап 11: ник читают шарды комнат (состав, события), а меняет реестр
    // (/nick) — из разных потоков и под разными замками. Поэтому ник под
    // собственным мьютексом пользователя, и отдаётся копией: ссылка на
    // строку, которую другой поток вот-вот заменит, висела бы.
    //
    // Мьютекс пользователя берётся последним и ни на что не ждёт внутри:
    // шард → пользователь и реестр → пользователь, но никогда наоборот.
    [[nodiscard]] std::string nick() const {
        const std::lock_guard lock(mutex_);
        return nick_;
    }

    // Меняет только реестр — при смене ника, вместе с ключом реестра.
    void rename(std::string nick) noexcept {
        const std::lock_guard lock(mutex_);
        nick_ = std::move(nick);
    }

    // Этап 9: когда пользователь в последний раз что-то делал — по
    // монотонным часам хранилища (IClock::now()). Отмечает хранилище.
    //
    // Этап 11: отметку ставит поток команды, читает сборщик неактивных
    // сессий — atomic. Порядок памяти по умолчанию: тема этапа 12.
    [[nodiscard]] std::chrono::steady_clock::time_point last_active() const noexcept { return last_active_.load(); }
    void touch(std::chrono::steady_clock::time_point at) noexcept { last_active_.store(at); }

    // Этап 11: в чате ли пользователь. Снимает реестр, когда пользователь
    // вышел или его отключил сборщик неактивных сессий; сессия, которая ещё
    // держит объект, по этому флагу узнаёт, что её больше нет.
    [[nodiscard]] bool connected() const noexcept { return connected_.load(); }
    void disconnect() noexcept { connected_.store(false); }

private:
    mutable std::mutex mutex_;
    std::atomic<bool> connected_{true};
    std::string nick_;
    std::atomic<std::chrono::steady_clock::time_point> last_active_{};
};

}  // namespace chat
