cmake_minimum_required(VERSION 3.28)
project(taskq LANGUAGES CXX)

# Этап 10: слои — taskq_domain, taskq_application, taskq_infrastructure — и
# публикация доменных событий в Kafka (docs/layers.md, docs/events.md).
#
# С этапа 5 — C++23. На лекции 5 разбирались концепции, ranges, оператор <=>
# и корутины; вместе с двадцать третьим стандартом приходят std::expected
# (он заменяет собственный Result этапа 3), std::print, std::generator и
# ranges::to.
#
# Лестница стандартов: этап 1 — C++14, этапы 2–4 — C++17, с этапа 5 — C++23.
# Так компилятор сам не даёт применить то, чего ещё не было на лекциях.
set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# CMake с C++20 и новее по умолчанию сканирует каждый исходник в поисках
# модулей. Модули в проекте — только эксперимент домашнего задания этапа 5,
# поэтому сканирование выключено везде и включается лишь для его целей.
set(CMAKE_CXX_SCAN_FOR_MODULES OFF)

# Общие для своих целей предупреждения. Намеренно не через CMAKE_CXX_FLAGS:
# иначе они распространятся и на исходники GoogleTest, загруженные через
# FetchContent, и их придётся отключать.
add_library(taskq_warnings INTERFACE)
target_compile_options(taskq_warnings INTERFACE -Wall -Wextra -Wshadow)

include(FetchContent)
FetchContent_Declare(googletest
    GIT_REPOSITORY https://github.com/google/googletest.git
    GIT_TAG        v1.15.2)
FetchContent_MakeAvailable(googletest)

# --- Этап 10: слои ----------------------------------------------------------
#
# Три библиотеки, зависимости только внутрь (docs/layers.md):
#
#   taskq_infrastructure ──► taskq_application ──► taskq_domain
#        │
#        └── PRIVATE lab::kafka
#
# У каждого слоя свой каталог заголовков, и цель видит только свой и те, что
# под ним: домену заголовки сервера и движков просто не найти. Пути
# включения при этом прежние — "taskq/task_store.hpp", "taskq/service.hpp", —
# каталог слоя добавляется к поиску, а не к имени.
#
# Домен не линкуется ни с чем, кроме стандартной библиотеки; что он
# действительно собирается и работает один, проверяет taskq_domain_isolated.
add_library(taskq_domain
    domain/src/payload.cpp
    domain/src/task.cpp
    domain/src/task_key.cpp
    domain/src/errors.cpp
    domain/src/validate.cpp
    domain/src/owning_buffer.cpp)
target_include_directories(taskq_domain PUBLIC domain/include)
target_link_libraries(taskq_domain PRIVATE taskq_warnings)

# Прикладной слой: сервис очереди с командами, их разбор, граница ошибок
# handle, порт журнала. Знает домен, не знает ни файлов, ни брокера.
add_library(taskq_application
    application/src/lexer.cpp
    application/src/convert.cpp
    application/src/commands.cpp
    application/src/runtime.cpp
    application/src/service.cpp
    application/src/handler.cpp)
target_include_directories(taskq_application PUBLIC application/include)
# Этап 11: сервис запускает потоки (сборщик аренд, PURGE), пул — тоже.
find_package(Threads REQUIRED)
target_link_libraries(taskq_application PUBLIC taskq_domain Threads::Threads PRIVATE taskq_warnings)

# Инфраструктура: индексы задач, файловый журнал, формат событий, адаптер Kafka и
# точка сборки. Обёртка брокера — PRIVATE: её заголовок не виден ни одной
# цели, которая линкуется с инфраструктурой.
#
# TASKQ_KAFKA=OFF собирает проект без обёртки — например, на машине, где она
# ещё не установлена. Сервис тогда работает без событий, --events отвергается.
option(TASKQ_KAFKA "Build the Kafka event publisher and taskq_tail (needs lab_kafka)" ON)
add_library(taskq_infrastructure
    infrastructure/src/log.cpp
    infrastructure/src/async_log.cpp
    infrastructure/src/engines.cpp
    infrastructure/src/event_wire.cpp
    infrastructure/src/compose.cpp)
target_include_directories(taskq_infrastructure PUBLIC infrastructure/include)
target_link_libraries(taskq_infrastructure PUBLIC taskq_application PRIVATE taskq_warnings)
if(TASKQ_KAFKA)
    find_package(lab_kafka QUIET)
    if(NOT lab_kafka_FOUND)
        message(FATAL_ERROR "lab_kafka not found. Install it (lab-kafka/install.sh) "
                            "or configure with -DTASKQ_KAFKA=OFF to build without events.")
    endif()
    target_sources(taskq_infrastructure PRIVATE infrastructure/src/kafka_publisher.cpp)
    target_link_libraries(taskq_infrastructure PRIVATE lab::kafka)
    target_compile_definitions(taskq_infrastructure PRIVATE TASKQ_WITH_KAFKA)
endif()

# taskq_core — все три слоя одним именем, для тестов и утилит прошлых этапов,
# которым нужна вся система. Своих исходников у неё нет.
add_library(taskq_core INTERFACE)
target_link_libraries(taskq_core INTERFACE taskq_infrastructure)

# Приложения — внешний круг: консольный клиент и подписчик.
add_executable(taskq_cli app/main.cpp)
target_link_libraries(taskq_cli PRIVATE taskq_infrastructure taskq_warnings)

if(TASKQ_KAFKA)
    add_executable(taskq_tail app/tail.cpp)
    target_link_libraries(taskq_tail PRIVATE taskq_infrastructure lab::kafka taskq_warnings)
endif()

# Этап 13: кодек работает только с буфером и стандартной библиотекой.
add_library(taskq_protocol protocol/src/protocol.cpp)
target_include_directories(taskq_protocol PUBLIC protocol/include)
target_link_libraries(taskq_protocol PRIVATE taskq_warnings)

enable_testing()

# Этап 14. Две реализации транспорта, одна программа и прежний кодек.
find_package(Boost REQUIRED)
foreach(client IN ITEMS taskq_client taskq_client_posix)
    add_executable(${client} client/main.cpp client/connection.cpp)
    target_link_libraries(${client} PRIVATE taskq_protocol taskq_warnings Threads::Threads)
endforeach()
target_link_libraries(taskq_client PRIVATE Boost::headers)
target_compile_definitions(taskq_client_posix PRIVATE CLIENT_POSIX)

add_executable(taskq_tests
    tests/test_protocol.cpp
    tests/test_task.cpp
    tests/test_owning_buffer.cpp
    tests/test_task_store.cpp
    tests/test_lexer.cpp
    tests/test_commands.cpp
    tests/test_lifetime.cpp
    tests/test_push_order.cpp
    tests/test_errors.cpp
    tests/test_state.cpp
    tests/test_validate.cpp
    tests/test_guarantee.cpp
    tests/test_handler.cpp
    tests/test_result.cpp
    tests/test_fuzz.cpp
    tests/test_payload.cpp
    tests/test_workers.cpp
    tests/test_cycle.cpp
    tests/test_concepts.cpp
    tests/test_list.cpp
    tests/test_task_key.cpp
    tests/test_generator.cpp
    tests/test_registry.cpp
    tests/test_convert.cpp
    tests/test_static_registry.cpp
    tests/test_queue_iterator.cpp
    tests/test_emplace.cpp
    tests/test_invalidation.cpp
    tests/test_hash_tables.cpp
    tests/test_engines.cpp
    tests/test_deadlines.cpp
    tests/test_list_page.cpp
    tests/test_retry.cpp
    tests/test_events.cpp
    tests/test_event_wire.cpp)
target_include_directories(taskq_tests PRIVATE tests tools)
target_link_libraries(taskq_tests PRIVATE taskq_protocol taskq_core taskq_warnings GTest::gtest_main)

# Этап 9: тесты, которым нужна файловая система, — отдельно. Модульные
# тесты (taskq_tests) не пишут файлов и не смотрят на настоящие часы: журнал
# и часы — порты с подставными реализациями. Здесь — файловый журнал и
# точка сборки с настоящими файлами; метка integration отделяет их в ctest
# (ctest -LE integration — только модульные).
add_executable(taskq_integration_tests
    tests/test_log.cpp
    tests/test_compose.cpp)
target_include_directories(taskq_integration_tests PRIVATE tests tools)
target_link_libraries(taskq_integration_tests PRIVATE taskq_core taskq_warnings GTest::gtest_main)

# Звёздочка этапа 1: порядок конструкторов при добавлении в std::vector.
add_executable(taskq_push_order tools/push_order.cpp)
target_include_directories(taskq_push_order PRIVATE tests)
target_link_libraries(taskq_push_order PRIVATE taskq_warnings)

# Звёздочка этапа 2: аллокации при разборе на std::string и std::string_view.
# Подмена operator new живёт только в этих двух программах.
add_executable(taskq_parse_allocations tools/parse_allocations.cpp tools/alloc_counter.cpp)
target_include_directories(taskq_parse_allocations PRIVATE tools)
target_link_libraries(taskq_parse_allocations PRIVATE taskq_core taskq_warnings)

add_executable(taskq_alloc_tests tests/test_allocations.cpp tools/alloc_counter.cpp)
target_include_directories(taskq_alloc_tests PRIVATE tools)
target_link_libraries(taskq_alloc_tests PRIVATE taskq_core taskq_warnings GTest::gtest_main)

# Этап 12: очередь без блокировок против мьютекса, спин против мьютекса
# (docs/benchmarks.md).
add_executable(taskq_bench_lockfree bench/bench_lockfree.cpp)
target_link_libraries(taskq_bench_lockfree PRIVATE taskq_core taskq_warnings)

# Этап 11: масштабирование по потокам — один мьютекс, шарды и shared_mutex;
# индекс «номер → шард» из одной полосы и из 64 (docs/benchmarks.md).
add_executable(taskq_bench_shards bench/bench_shards.cpp)
target_link_libraries(taskq_bench_shards PRIVATE taskq_core taskq_warnings)

# Этап 7: замеры контейнеров. Собираются всегда, запускаются руками и только
# из оптимизированной сборки — цифры отладочной ничего не говорят. Результаты
# и выводы — docs/benchmarks.md. Этап 8: замер движков, звёздочка с открытой
# адресацией и гистограмма хеша номеров (docs/hashing.md).
foreach(bench taskq_bench_queue taskq_bench_index taskq_bench_engines taskq_bench_open taskq_id_histogram)
    string(REPLACE "taskq_" "" source ${bench})
    add_executable(${bench} bench/${source}.cpp tools/alloc_counter.cpp)
    target_include_directories(${bench} PRIVATE tools bench domain/include infrastructure/include)
    target_link_libraries(${bench} PRIVATE taskq_warnings)
endforeach()
# Замер движков идёт через хранилище целиком, а ему нужны исключения из ядра.
target_link_libraries(taskq_bench_engines PRIVATE taskq_core)

# Домашнее задание этапа 7: обход очереди с удалением внутри цикла.
# Намеренно неопределённое поведение. Санитайзер адресов его не видит — чтение
# освобождённого узла происходит внутри libstdc++.so (docs/iterators.md); видят
# valgrind и отладочный режим libstdc++. taskq_invalidation_demo — для
# valgrind, в обычную сборку не входит. taskq_invalidation_debug —
# отладочный режим, и тест ctest ждёт от него сообщения о недействительном
# итераторе. С taskq_core программа не связывается: отладочный режим меняет
# устройство контейнеров, и смешивать его с библиотекой без него нельзя.
add_executable(taskq_invalidation_demo EXCLUDE_FROM_ALL tools/invalidation_demo.cpp)
target_include_directories(taskq_invalidation_demo PRIVATE domain/include)
target_link_libraries(taskq_invalidation_demo PRIVATE taskq_warnings)

add_executable(taskq_invalidation_debug tools/invalidation_demo.cpp)
target_include_directories(taskq_invalidation_debug PRIVATE domain/include)
target_compile_definitions(taskq_invalidation_debug PRIVATE _GLIBCXX_DEBUG)
target_link_libraries(taskq_invalidation_debug PRIVATE taskq_warnings)
add_test(NAME taskq_invalidation_detected
         COMMAND ${CMAKE_COMMAND} -DPROGRAM=$<TARGET_FILE:taskq_invalidation_debug>
                 "-DEXPECT=singular iterator"
                 -P ${CMAKE_SOURCE_DIR}/cmake/expect_runtime_failure.cmake)

# --- Этап 10: проверки слоёв ------------------------------------------------
#
# Домен собирается и работает один: программа линкуется только с
# taskq_domain и подставляет свой индекс задач. Протечка зависимости наружу —
# ошибка сборки или линковки этой цели.
add_executable(taskq_domain_isolated tests/isolation/domain_only.cpp)
target_link_libraries(taskq_domain_isolated PRIVATE taskq_domain taskq_warnings)
add_test(NAME taskq_domain_isolated COMMAND taskq_domain_isolated)

# Ни слова о брокере в ядре — даже в комментариях.
add_test(NAME taskq_core_knows_no_broker
         COMMAND ${CMAKE_COMMAND} -DROOT=${CMAKE_SOURCE_DIR} "-DDIRS=domain;application" -DWORD=kafka
                 -P ${CMAKE_SOURCE_DIR}/cmake/expect_no_mention.cmake)

# Сквозной тест с брокером — на макете кластера из librdkafka внутри
# процесса: настоящий протокол, но без Docker. Собирается, только если в
# системе есть rdkafka_mock.h. Модульные тесты (taskq_tests) брокера не
# требуют вовсе и проходят при остановленном стенде.
if(TASKQ_KAFKA)
    find_path(TASKQ_RDKAFKA_MOCK_DIR librdkafka/rdkafka_mock.h HINTS ${RDKAFKA_INCLUDE_DIRS})
    # Этап 11: под санитайзером потоков сквозной тест не собирается.
    # librdkafka собрана без TSan, её фоновые потоки санитайзер не видит, и
    # макет кластера падает внутри библиотеки — не в нашем коде. Гонки
    # нашего кода санитайзер проверяет на остальных тестах.
    if(TASKQ_RDKAFKA_MOCK_DIR AND CMAKE_CXX_FLAGS MATCHES "sanitize=thread")
        message(STATUS "ThreadSanitizer: taskq_kafka_tests is not built (librdkafka is not instrumented)")
    elseif(TASKQ_RDKAFKA_MOCK_DIR)
        add_executable(taskq_kafka_tests tests/test_kafka.cpp)
        target_include_directories(taskq_kafka_tests PRIVATE tests ${TASKQ_RDKAFKA_MOCK_DIR})
        target_link_libraries(taskq_kafka_tests PRIVATE taskq_core lab::kafka PkgConfig::RDKAFKA taskq_warnings
                                                       GTest::gtest_main)
    else()
        message(STATUS "rdkafka_mock.h not found: taskq_kafka_tests is not built")
    endif()
endif()

# Этап 11: многопоточные тесты — отдельной программой: синхронизация не
# зависит от движка индекса, и прогонять их на каждом движке незачем.
# Метка concurrency: ctest -L concurrency, в первую очередь под TSan. Тесты на
# дедлок запускают дочерние процессы (tests/concurrency/child_process.hpp).
add_executable(taskq_concurrency_tests
    tests/concurrency/test_deadlock.cpp
    tests/concurrency/test_state_race.cpp
    tests/concurrency/test_load.cpp
    tests/concurrency/test_reaper.cpp
    tests/concurrency/test_pool.cpp
    tests/concurrency/test_async_log.cpp
    tests/concurrency/test_lockfree.cpp
    tests/concurrency/test_runtime.cpp)
target_include_directories(taskq_concurrency_tests PRIVATE tests tests/concurrency)
target_link_libraries(taskq_concurrency_tests PRIVATE taskq_core taskq_warnings GTest::gtest_main)

include(GoogleTest)

# Сервер на loopback запускает обе программы как отдельные процессы.
add_executable(taskq_network_tests tests/test_network.cpp)
target_link_libraries(taskq_network_tests PRIVATE Boost::headers Threads::Threads taskq_warnings GTest::gtest_main)
target_compile_definitions(taskq_network_tests PRIVATE
    ASIO_CLIENT="$<TARGET_FILE:taskq_client>"
    POSIX_CLIENT="$<TARGET_FILE:taskq_client_posix>")
add_dependencies(taskq_network_tests taskq_client taskq_client_posix)
gtest_discover_tests(taskq_network_tests NO_PRETTY_VALUES PROPERTIES LABELS network TIMEOUT 12)

gtest_discover_tests(taskq_concurrency_tests PROPERTIES LABELS concurrency TIMEOUT 300 RUN_SERIAL TRUE)
gtest_discover_tests(taskq_tests)
gtest_discover_tests(taskq_alloc_tests)
gtest_discover_tests(taskq_integration_tests PROPERTIES LABELS integration)
if(TARGET taskq_kafka_tests)
    gtest_discover_tests(taskq_kafka_tests PROPERTIES LABELS "integration\\;kafka" TIMEOUT 120
                         RUN_SERIAL TRUE DISCOVERY_TIMEOUT 30)
endif()

# Этап 8: тот же набор тестов на каждом движке индекса по номеру, без единой
# правки в тестах. Движок по умолчанию берётся из переменной окружения
# TASKQ_ENGINE (engine_kind.hpp), и ctest запускает набор ещё трижды — на
# собственной хеш-таблице, на ней же с заведомо плохой хеш-функцией и на
# открытой адресации. Имена тестов получают приставку движка:
# hash/Service.PollRespectsPriorityThenOrder.
foreach(engine hash bad-hash open)
    gtest_discover_tests(taskq_tests TEST_PREFIX "${engine}/"
                         PROPERTIES ENVIRONMENT "TASKQ_ENGINE=${engine}")
endforeach()

# Этап 3, второй путь: цена исключений и std::expected без ошибок и с
# ошибками. С этапа 6 меряется лексер: разбор команд ушёл в реестр.
add_executable(taskq_error_cost tools/error_cost.cpp)
target_include_directories(taskq_error_cost PRIVATE tools)
target_link_libraries(taskq_error_cost PRIVATE taskq_core taskq_warnings)

# Учебная демонстрация висячего представления. В обычную сборку не входит.
add_executable(taskq_dangling_demo EXCLUDE_FROM_ALL tests/dangling_demo.cpp)
target_link_libraries(taskq_dangling_demo PRIVATE taskq_core taskq_warnings)

# Звёздочка этапа 4: цикл из shared_ptr. taskq_cycle_demo — исправленный
# вариант, задача держит воркера через weak_ptr; входит в обычную сборку.
# taskq_cycle_leak — тот же код под флагом TASKQ_LEAKING_CYCLE, задача держит
# воркера через shared_ptr. В обычную сборку не входит: программа намеренно
# теряет память. Запускать под санитайзером адресов, он покажет утечку.
add_executable(taskq_cycle_demo tools/cycle_demo.cpp)
target_include_directories(taskq_cycle_demo PRIVATE tools)
target_link_libraries(taskq_cycle_demo PRIVATE taskq_warnings)

add_executable(taskq_cycle_leak EXCLUDE_FROM_ALL tools/cycle_demo.cpp)
target_include_directories(taskq_cycle_leak PRIVATE tools)
target_compile_definitions(taskq_cycle_leak PRIVATE TASKQ_LEAKING_CYCLE)
target_link_libraries(taskq_cycle_leak PRIVATE taskq_warnings)

# --- Этап 5: программы, которые не должны собираться -----------------------
#
# Каждая — отдельная цель вне обычной сборки и тест, который пытается её
# собрать и проверяет, что сборка упала, причём по ожидаемой причине: вывод
# компилятора сверяется с образцом. Так «не компилируется» становится
# проверяемым утверждением, а не словами в README.
function(taskq_expect_compile_failure name source expect)
    add_executable(${name} EXCLUDE_FROM_ALL ${source})
    target_link_libraries(${name} PRIVATE taskq_core taskq_warnings)
    add_test(NAME ${name}
             COMMAND ${CMAKE_COMMAND} -DBUILD_DIR=${CMAKE_BINARY_DIR} -DTARGET=${name}
                     "-DEXPECT=${expect}"
                     -P ${CMAKE_SOURCE_DIR}/cmake/expect_compile_failure.cmake)
endfunction()

# Конвейер над временным контейнером: ranges::find возвращает
# std::ranges::dangling вместо итератора.
taskq_expect_compile_failure(taskq_dangling_range_fail tests/compile_fail/dangling_range.cpp
                             "dangling")

# Одна и та же ошибка — имя очереди числом — с концепцией и с enable_if.
# Сравнение диагностики — в docs/concepts.md.
taskq_expect_compile_failure(taskq_concept_diagnostics_fail tests/compile_fail/concept_name.cpp
                             "NameLike")
taskq_expect_compile_failure(taskq_enable_if_diagnostics_fail tests/compile_fail/enable_if_name.cpp
                             "enable_if")

# Этап 6: обработчик с параметром, который convert не умеет, — концепция
# CommandHandler отвергает его в строке регистрации.
taskq_expect_compile_failure(taskq_bad_handler_fail tests/compile_fail/bad_handler.cpp
                             "ArgumentsSupported")

# Звёздочка этапа 6: повтор имени в StaticRegistry — static_assert.
taskq_expect_compile_failure(taskq_duplicate_command_fail tests/compile_fail/duplicate_command.cpp
                             "duplicate command name")

# Домашнее задание этапа 5: модули. Включаются явно, -DTASKQ_MODULES=ON:
# поддержка в CMake, Ninja и компиляторах всё ещё неровная, и обычная сборка
# от неё зависеть не должна. Что получилось и что нет — docs/modules.md.
option(TASKQ_MODULES "Build the C++ modules experiment (stage 5 homework)" OFF)
if(TASKQ_MODULES)
    add_library(taskq_state_module)
    set_target_properties(taskq_state_module PROPERTIES CXX_SCAN_FOR_MODULES ON)
    target_sources(taskq_state_module PUBLIC FILE_SET CXX_MODULES FILES modules/taskq.state.cppm)
    target_link_libraries(taskq_state_module PRIVATE taskq_warnings)
    add_executable(taskq_modules_demo modules/demo.cpp)
    set_target_properties(taskq_modules_demo PROPERTIES CXX_SCAN_FOR_MODULES ON)
    target_link_libraries(taskq_modules_demo PRIVATE taskq_state_module taskq_warnings)
endif()
