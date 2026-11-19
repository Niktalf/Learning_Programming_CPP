#pragma once

#include <atomic>
#include <chrono>
#include <cstddef>
#include <deque>
#include <iterator>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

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
    // сессий — atomic.
    //
    // Этап 12: relaxed. Отметка — на каждой команде, то есть на горячем
    // пути. Сборщику нужно само значение — давно ли был пользователь, — и
    // никаких других данных по нему он не читает: отметка ничего не
    // публикует. Опоздавшее на миг значение безвредно: сборщик отключит
    // пользователя на проход позже или раньше, а проверка connected и
    // отключение всё равно идут под мьютексом реестра.
    [[nodiscard]] std::chrono::steady_clock::time_point last_active() const noexcept {
        return last_active_.load(std::memory_order_relaxed);
    }
    void touch(std::chrono::steady_clock::time_point at) noexcept {
        last_active_.store(at, std::memory_order_relaxed);
    }

    // Этап 11: в чате ли пользователь. Снимает реестр, когда пользователь
    // вышел или его отключил сборщик неактивных сессий; сессия, которая ещё
    // держит объект, по этому флагу узнаёт, что её больше нет.
    //
    // Порядок по умолчанию (seq_cst), и ослаблять его незачем: флаг читают
    // раз на команду, и по нему решают, жива ли сессия, — пусть эта
    // проверка будет самой строгой.
    [[nodiscard]] bool connected() const noexcept { return connected_.load(); }
    // Этап 12: true — флаг снял этот вызов (exchange: снять и узнать прежнее —
    // одна операция); false — пользователя уже отключили.
    bool disconnect() noexcept { return connected_.exchange(false); }

    // Этап 12: входящие сообщения. Кладёт поток доставки (Server), забирает
    // сессия: в консоли — командой /inbox, на этапе 15 — сетевая сессия,
    // записью в сокет. Свой мьютекс, отдельный от ника: поток доставки
    // берёт только его и ни на что под ним не ждёт. Переполненный ящик
    // теряет самые старые строки: медленный получатель не должен копить
    // память без предела.
    static constexpr std::size_t inbox_limit = 1000;

    void deliver(std::string line) {
        const std::lock_guard lock(inbox_mutex_);
        inbox_.push_back(std::move(line));
        if (inbox_.size() > inbox_limit) {
            inbox_.pop_front();
        }
    }

    [[nodiscard]] std::vector<std::string> take_inbox() {
        const std::lock_guard lock(inbox_mutex_);
        std::vector<std::string> taken(std::make_move_iterator(inbox_.begin()), std::make_move_iterator(inbox_.end()));
        inbox_.clear();
        return taken;
    }

private:
    mutable std::mutex mutex_;
    std::atomic<bool> connected_{true};
    std::string nick_;
    std::atomic<std::chrono::steady_clock::time_point> last_active_{};
    std::mutex inbox_mutex_;
    std::deque<std::string> inbox_;
};

}  // namespace chat
