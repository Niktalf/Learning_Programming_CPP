#pragma once

#include <atomic>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>

namespace taskq {

// Этап 12: публикация неизменяемого объекта через атомарный указатель.
//
// Издатель строит новый объект целиком, а потом одной атомарной записью
// делает его текущим. Читатель одной атомарной загрузкой получает указатель и
// читает объект без замков. Объект после публикации не меняется никогда:
// новая версия — новый объект. Поэтому читатель видит либо старую версию,
// либо новую, и никогда — смесь полей двух версий.
//
// Порядки памяти — параметры, ради теста, который показывает, что будет без
// release и acquire (tests/concurrency/test_runtime.cpp). Рабочие —
// release у store и acquire у load:
//
//   издатель:  fresh->a = 1; fresh->b = 2;      // построение объекта
//              current_.store(fresh, release);  // публикация
//   читатель:  p = current_.load(acquire);      // тот же указатель
//              use(p->a, p->b);                 // видит 1 и 2
//
// release запрещает переставить записи построения после записи указателя —
// и компилятору, и процессору. acquire запрещает переставить чтения полей
// раньше чтения указателя. Вместе они дают отношение «синхронизируется с»:
// всё, что издатель записал до store, видно читателю после load, вернувшего
// это значение. Это отношение между двумя операциями над одной переменной, а
// не глобальный барьер. Подробный разбор — docs/memory-model.md.
//
// Освобождение старых версий. Читатель мог получить указатель на старую
// версию и ещё читать её, когда издатель публикует новую: освободить старую
// сразу — чтение освобождённой памяти. Когда её можно освободить, знает
// только механизм, который следит за читателями: hazard pointers или RCU.
// Здесь его нет, и все версии живут до разрушения объекта (all_). Это
// ограниченная утечка: по объекту на каждый CONFIG SET. Для конфигурации,
// которую меняют руками, это приемлемо; для данных, которые публикуются
// тысячи раз в секунду, — нет.
template <class T, std::memory_order Load = std::memory_order_acquire,
          std::memory_order Store = std::memory_order_release>
class Published {
public:
    explicit Published(T initial) { publish(std::move(initial)); }

    Published(const Published&) = delete;
    Published& operator=(const Published&) = delete;

    // Текущая версия. Ссылка действительна, пока жив Published.
    [[nodiscard]] const T& get() const noexcept { return *current_.load(Load); }

    // Чтение, изменение и публикация — для CONFIG SET. Писатели между собой —
    // под мьютексом: два CONFIG SET, меняющих разные поля, иначе оба
    // скопировали бы одну версию, и изменение первого потерялось бы. Мьютекс
    // здесь защищает связную операцию «прочитать текущую, построить новую,
    // опубликовать» — атомик на указатель её не заменяет. Читатели мьютекса не
    // берут никогда.
    //
    // change(T&) правит копию текущей версии и возвращает true, если её надо
    // опубликовать; false — отказ, и текущей остаётся прежняя.
    template <class F>
    bool update(F&& change) {
        const std::lock_guard lock(writers_);
        // relaxed: указатель последний раз записывали тоже под writers_, и
        // мьютекс уже упорядочил ту запись с этим чтением.
        T next = *current_.load(std::memory_order_relaxed);
        if (!std::forward<F>(change)(next)) {
            return false;
        }
        publish_locked(std::move(next));
        return true;
    }

    void publish(T next) {
        const std::lock_guard lock(writers_);
        publish_locked(std::move(next));
    }

private:
    void publish_locked(T next) {
        auto fresh = std::make_unique<const T>(std::move(next));
        const T* const raw = fresh.get();
        all_.push_back(std::move(fresh));
        current_.store(raw, Store);
    }

    std::atomic<const T*> current_{nullptr};
    std::mutex writers_;
    std::vector<std::unique_ptr<const T>> all_;   // все версии: освобождаются вместе с объектом
};

}  // namespace taskq
