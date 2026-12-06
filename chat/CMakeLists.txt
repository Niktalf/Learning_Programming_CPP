cmake_minimum_required(VERSION 3.28)
project(chat LANGUAGES CXX)

# Этап 10: слои — chat_domain, chat_application, chat_infrastructure — и
# публикация доменных событий в Kafka (docs/layers.md, docs/events.md).
#
# С этапа 5 — C++23. На лекции 5 разбирались концепции, ranges, оператор <=>
# и корутины; вместе с двадцать третьим стандартом приходят std::expected
# (он заменяет собственный Result этапа 3), std::print, std::generator,
# views::enumerate и ranges::to.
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
add_library(chat_warnings INTERFACE)
target_compile_options(chat_warnings INTERFACE -Wall -Wextra -Wshadow)

include(FetchContent)
FetchContent_Declare(googletest
    GIT_REPOSITORY https://github.com/google/googletest.git
    GIT_TAG        v1.15.2)
FetchContent_MakeAvailable(googletest)

# --- Этап 10: слои ----------------------------------------------------------
#
# Три библиотеки, зависимости только внутрь (docs/layers.md):
#
#   chat_infrastructure ──► chat_application ──► chat_domain
#        │
#        └── PRIVATE lab::kafka
#
# У каждого слоя свой каталог заголовков, и цель видит только свой и те, что
# под ним: домену заголовки сервера и движков просто не найти. Пути
# включения при этом прежние — "chat/chat_store.hpp", "chat/server.hpp", —
# каталог слоя добавляется к поиску, а не к имени.
#
# Домен не линкуется ни с чем, кроме стандартной библиотеки; что он
# действительно собирается и работает один, проверяет chat_domain_isolated.
add_library(chat_domain
    domain/src/message.cpp
    domain/src/message_id.cpp
    domain/src/errors.cpp
    domain/src/validate.cpp
    domain/src/owning_buffer.cpp)
target_include_directories(chat_domain PUBLIC domain/include)
# Этап 11: шарды с мьютексами — в домене, и потоки нужны с него.
# Threads::Threads — переносимый способ сказать «-pthread».
find_package(Threads REQUIRED)
target_link_libraries(chat_domain PUBLIC Threads::Threads PRIVATE chat_warnings)

# Прикладной слой: команды, их разбор, сервер с границей ошибок, порт
# журнала. Знает домен, не знает ни файлов, ни брокера.
add_library(chat_application
    application/src/lexer.cpp
    application/src/convert.cpp
    application/src/commands.cpp
    application/src/runtime.cpp
    application/src/server.cpp
    application/src/reply.cpp)
target_include_directories(chat_application PUBLIC application/include)
target_link_libraries(chat_application PUBLIC chat_domain PRIVATE chat_warnings)

# Инфраструктура: движки, файловый журнал, формат событий, адаптер Kafka и
# точка сборки. Обёртка брокера — PRIVATE: её заголовок не виден ни одной
# цели, которая линкуется с инфраструктурой.
#
# CHAT_KAFKA=OFF собирает проект без обёртки — например, на машине, где она
# ещё не установлена. Сервер тогда работает без событий, --events отвергается.
option(CHAT_KAFKA "Build the Kafka event publisher and chat_tail (needs lab_kafka)" ON)
add_library(chat_infrastructure
    infrastructure/src/log.cpp
    infrastructure/src/engines.cpp
    infrastructure/src/event_wire.cpp
    infrastructure/src/async_log.cpp
    infrastructure/src/file_archive.cpp
    infrastructure/src/compose.cpp)
target_include_directories(chat_infrastructure PUBLIC infrastructure/include)
target_link_libraries(chat_infrastructure PUBLIC chat_application PRIVATE chat_warnings)
if(CHAT_KAFKA)
    find_package(lab_kafka QUIET)
    if(NOT lab_kafka_FOUND)
        message(FATAL_ERROR "lab_kafka not found. Install it (lab-kafka/install.sh) "
                            "or configure with -DCHAT_KAFKA=OFF to build without events.")
    endif()
    target_sources(chat_infrastructure PRIVATE infrastructure/src/kafka_publisher.cpp)
    target_link_libraries(chat_infrastructure PRIVATE lab::kafka)
    target_compile_definitions(chat_infrastructure PRIVATE CHAT_WITH_KAFKA)
endif()

# chat_core — все три слоя одним именем, для тестов и утилит прошлых этапов,
# которым нужна вся система. Своих исходников у неё нет.
add_library(chat_core INTERFACE)
target_link_libraries(chat_core INTERFACE chat_infrastructure)

# Приложения — внешний круг: консольный клиент и подписчик.
add_executable(chat_cli app/main.cpp)
target_link_libraries(chat_cli PRIVATE chat_infrastructure chat_warnings)

if(CHAT_KAFKA)
    add_executable(chat_tail app/tail.cpp)
    target_link_libraries(chat_tail PRIVATE chat_infrastructure lab::kafka chat_warnings)
endif()

# Этап 13: кодек работает только с буфером и стандартной библиотекой.
add_library(chat_protocol protocol/src/protocol.cpp)
target_include_directories(chat_protocol PUBLIC protocol/include)
target_link_libraries(chat_protocol PRIVATE chat_warnings)

enable_testing()

# Этап 14. Две реализации транспорта, одна программа и прежний кодек.
find_package(Boost REQUIRED)
foreach(client IN ITEMS chat_client chat_client_posix)
    add_executable(${client} client/main.cpp client/connection.cpp)
    target_link_libraries(${client} PRIVATE chat_protocol chat_warnings Threads::Threads)
endforeach()
target_link_libraries(chat_client PRIVATE Boost::headers)
target_compile_definitions(chat_client_posix PRIVATE CLIENT_POSIX)

add_executable(chat_tests
    tests/test_protocol.cpp
    tests/test_message.cpp
    tests/test_owning_buffer.cpp
    tests/test_chat_store.cpp
    tests/test_lexer.cpp
    tests/test_commands.cpp
    tests/test_lifetime.cpp
    tests/test_push_order.cpp
    tests/test_errors.cpp
    tests/test_validate.cpp
    tests/test_guarantee.cpp
    tests/test_server.cpp
    tests/test_result.cpp
    tests/test_fuzz.cpp
    tests/test_members.cpp
    tests/test_cycle.cpp
    tests/test_concepts.cpp
    tests/test_history.cpp
    tests/test_message_id.cpp
    tests/test_generator.cpp
    tests/test_registry.cpp
    tests/test_convert.cpp
    tests/test_static_registry.cpp
    tests/test_ring_buffer.cpp
    tests/test_emplace.cpp
    tests/test_invalidation.cpp
    tests/test_hash_tables.cpp
    tests/test_engines.cpp
    tests/test_time_index.cpp
    tests/test_rooms_page.cpp
    tests/test_clock.cpp
    tests/test_events.cpp
    tests/test_event_wire.cpp)
target_include_directories(chat_tests PRIVATE tests tools)
target_link_libraries(chat_tests PRIVATE chat_protocol chat_core chat_warnings GTest::gtest_main)

# Этап 9: тесты, которым нужна файловая система, — отдельно. Модульные
# тесты (chat_tests) не пишут файлов и не смотрят на настоящие часы: журнал
# и часы — порты с подставными реализациями. Здесь — файловый журнал и
# точка сборки с настоящими файлами; метка integration отделяет их в ctest
# (ctest -LE integration — только модульные).
add_executable(chat_integration_tests
    tests/test_log.cpp
    tests/test_compose.cpp)
target_include_directories(chat_integration_tests PRIVATE tests tools)
target_link_libraries(chat_integration_tests PRIVATE chat_core chat_warnings GTest::gtest_main)

# Звёздочка этапа 1: порядок конструкторов при добавлении в std::vector.
add_executable(chat_push_order tools/push_order.cpp)
target_include_directories(chat_push_order PRIVATE tests)
target_link_libraries(chat_push_order PRIVATE chat_warnings)

# Звёздочка этапа 2: аллокации при разборе на std::string и std::string_view.
# Подмена operator new живёт только в этих двух программах.
add_executable(chat_parse_allocations tools/parse_allocations.cpp tools/alloc_counter.cpp)
target_include_directories(chat_parse_allocations PRIVATE tools)
target_link_libraries(chat_parse_allocations PRIVATE chat_core chat_warnings)

add_executable(chat_alloc_tests tests/test_allocations.cpp tools/alloc_counter.cpp)
target_include_directories(chat_alloc_tests PRIVATE tools)
target_link_libraries(chat_alloc_tests PRIVATE chat_core chat_warnings GTest::gtest_main)

# Этап 7: замеры контейнеров. Собираются всегда, запускаются руками и только
# из оптимизированной сборки — цифры отладочной ничего не говорят. Результаты
# и выводы — docs/benchmarks.md. Этап 8: замер движков, звёздочка с открытой
# адресацией и гистограмма хеша ников (docs/hashing.md).
foreach(bench chat_bench_history chat_bench_tables chat_bench_engines chat_bench_open chat_nick_histogram)
    string(REPLACE "chat_" "" source ${bench})
    add_executable(${bench} bench/${source}.cpp tools/alloc_counter.cpp)
    target_include_directories(${bench} PRIVATE tools bench domain/include infrastructure/include)
    target_link_libraries(${bench} PRIVATE chat_warnings)
endforeach()
# Замер движков идёт через хранилище целиком, а ему нужны исключения из ядра.
target_link_libraries(chat_bench_engines PRIVATE chat_core)

# Этап 12: очередь без блокировок против мьютекса, спин против мьютекса
# (docs/benchmarks.md).
add_executable(chat_bench_lockfree bench/bench_lockfree.cpp)
target_link_libraries(chat_bench_lockfree PRIVATE chat_core chat_warnings)

# Этап 11: масштабирование по потокам — один мьютекс, шарды, shared_mutex и
# узкое место реестра ников (docs/benchmarks.md). Нужен сервер целиком.
add_executable(chat_bench_shards bench/bench_shards.cpp)
target_link_libraries(chat_bench_shards PRIVATE chat_core chat_infrastructure chat_warnings)

# Домашнее задание этапа 7: обход участников с удалением внутри цикла.
# Намеренно неопределённое поведение. Санитайзер адресов его не видит — чтение
# освобождённого узла происходит внутри libstdc++.so, которая не
# инструментирована (docs/iterators.md); видят valgrind и отладочный режим
# libstdc++. chat_invalidation_demo — обычная сборка, для valgrind, в обычную
# сборку не входит. chat_invalidation_debug — отладочный режим, и тест
# ctest ждёт от него сообщения о недействительном итераторе. С chat_core
# программа не связывается: отладочный режим меняет устройство контейнеров,
# и смешивать его с библиотекой, собранной без него, нельзя.
add_executable(chat_invalidation_demo EXCLUDE_FROM_ALL tools/invalidation_demo.cpp)
target_include_directories(chat_invalidation_demo PRIVATE domain/include)
target_link_libraries(chat_invalidation_demo PRIVATE chat_warnings)

add_executable(chat_invalidation_debug tools/invalidation_demo.cpp)
target_include_directories(chat_invalidation_debug PRIVATE domain/include)
target_compile_definitions(chat_invalidation_debug PRIVATE _GLIBCXX_DEBUG)
target_link_libraries(chat_invalidation_debug PRIVATE chat_warnings)
add_test(NAME chat_invalidation_detected
         COMMAND ${CMAKE_COMMAND} -DPROGRAM=$<TARGET_FILE:chat_invalidation_debug>
                 "-DEXPECT=singular iterator"
                 -P ${CMAKE_SOURCE_DIR}/cmake/expect_runtime_failure.cmake)

# Этап 11: многопоточные тесты — отдельной программой: синхронизация от
# движка не зависит, и прогонять их на каждом незачем; к тому же тесты на
# дедлок запускают дочерние процессы (tests/concurrency/child_process.hpp).
add_executable(chat_concurrency_tests
    tests/concurrency/test_deadlock.cpp
    tests/concurrency/test_load.cpp
    tests/concurrency/test_pool.cpp
    tests/concurrency/test_sweeper.cpp
    tests/concurrency/test_async_log.cpp
    tests/concurrency/test_lockfree.cpp
    tests/concurrency/test_runtime.cpp)
target_include_directories(chat_concurrency_tests PRIVATE tests tests/concurrency)
target_link_libraries(chat_concurrency_tests PRIVATE chat_core chat_warnings GTest::gtest_main)

# --- Этап 10: проверки слоёв ------------------------------------------------
#
# Домен собирается и работает один: программа линкуется только с
# chat_domain и подставляет свои данные чата. Протечка зависимости наружу —
# ошибка сборки или линковки этой цели.
add_executable(chat_domain_isolated tests/isolation/domain_only.cpp)
target_link_libraries(chat_domain_isolated PRIVATE chat_domain chat_warnings)
add_test(NAME chat_domain_isolated COMMAND chat_domain_isolated)

# Ни слова о брокере в ядре — даже в комментариях.
add_test(NAME chat_core_knows_no_broker
         COMMAND ${CMAKE_COMMAND} -DROOT=${CMAKE_SOURCE_DIR} "-DDIRS=domain;application" -DWORD=kafka
                 -P ${CMAKE_SOURCE_DIR}/cmake/expect_no_mention.cmake)

# Сквозной тест с брокером — на макете кластера из librdkafka внутри
# процесса: настоящий протокол, но без Docker. Собирается, только если в
# системе есть rdkafka_mock.h. Модульные тесты (chat_tests) брокера не
# требуют вовсе и проходят при остановленном стенде.
if(CHAT_KAFKA)
    find_path(CHAT_RDKAFKA_MOCK_DIR librdkafka/rdkafka_mock.h HINTS ${RDKAFKA_INCLUDE_DIRS})
    # Этап 11: под санитайзером потоков сквозной тест не собирается.
    # librdkafka собрана без TSan, её фоновые потоки санитайзер не видит, и
    # макет кластера падает внутри библиотеки — не в нашем коде. Гонки
    # нашего кода санитайзер проверяет на остальных тестах.
    if(CHAT_RDKAFKA_MOCK_DIR AND CMAKE_CXX_FLAGS MATCHES "sanitize=thread")
        message(STATUS "ThreadSanitizer: chat_kafka_tests is not built (librdkafka is not instrumented)")
    elseif(CHAT_RDKAFKA_MOCK_DIR)
        add_executable(chat_kafka_tests tests/test_kafka.cpp)
        target_include_directories(chat_kafka_tests PRIVATE tests ${CHAT_RDKAFKA_MOCK_DIR})
        target_link_libraries(chat_kafka_tests PRIVATE chat_core lab::kafka PkgConfig::RDKAFKA chat_warnings
                                                       GTest::gtest_main)
    else()
        message(STATUS "rdkafka_mock.h not found: chat_kafka_tests is not built")
    endif()
endif()

include(GoogleTest)

# Сервер на loopback запускает обе программы как отдельные процессы.
add_executable(chat_network_tests tests/test_network.cpp)
target_link_libraries(chat_network_tests PRIVATE Boost::headers Threads::Threads chat_warnings GTest::gtest_main)
target_compile_definitions(chat_network_tests PRIVATE
    ASIO_CLIENT="$<TARGET_FILE:chat_client>"
    POSIX_CLIENT="$<TARGET_FILE:chat_client_posix>")
add_dependencies(chat_network_tests chat_client chat_client_posix)
gtest_discover_tests(chat_network_tests NO_PRETTY_VALUES PROPERTIES LABELS network TIMEOUT 12)

gtest_discover_tests(chat_tests)
gtest_discover_tests(chat_alloc_tests)
gtest_discover_tests(chat_integration_tests PROPERTIES LABELS integration)
gtest_discover_tests(chat_concurrency_tests PROPERTIES LABELS concurrency TIMEOUT 300 RUN_SERIAL TRUE)
if(TARGET chat_kafka_tests)
    gtest_discover_tests(chat_kafka_tests PROPERTIES LABELS "integration\\;kafka" TIMEOUT 120
                         RUN_SERIAL TRUE DISCOVERY_TIMEOUT 30)
endif()

# Этап 8: тот же набор тестов на каждом движке хранилища, без единой правки
# в тестах. Движок по умолчанию берётся из переменной окружения CHAT_ENGINE
# (engine_kind.hpp), и ctest запускает набор ещё трижды — на собственной
# хеш-таблице, на ней же с заведомо плохой хеш-функцией и на открытой
# адресации. Имена тестов получают приставку движка: hash/Commands.JoinAndWho.
foreach(engine hash bad-hash open)
    gtest_discover_tests(chat_tests TEST_PREFIX "${engine}/"
                         PROPERTIES ENVIRONMENT "CHAT_ENGINE=${engine}")
endforeach()

# Этап 3, второй путь: цена исключений и std::expected без ошибок и с
# ошибками. С этапа 6 меряется лексер: разбор команд ушёл в реестр.
add_executable(chat_error_cost tools/error_cost.cpp)
target_include_directories(chat_error_cost PRIVATE tools)
target_link_libraries(chat_error_cost PRIVATE chat_core chat_warnings)

# Учебная демонстрация висячего представления. В обычную сборку не входит.
add_executable(chat_dangling_demo EXCLUDE_FROM_ALL tests/dangling_demo.cpp)
target_link_libraries(chat_dangling_demo PRIVATE chat_core chat_warnings)

# Звёздочка этапа 4: цикл из shared_ptr. chat_cycle_demo — исправленный
# вариант, комната держит участников через weak_ptr; входит в обычную сборку.
# chat_cycle_leak — тот же код под флагом CHAT_LEAKING_CYCLE, комната держит
# участников через shared_ptr. В обычную сборку не входит: программа намеренно
# теряет память. Запускать под санитайзером адресов, он покажет утечку.
add_executable(chat_cycle_demo tools/cycle_demo.cpp)
target_include_directories(chat_cycle_demo PRIVATE tools)
target_link_libraries(chat_cycle_demo PRIVATE chat_warnings)

add_executable(chat_cycle_leak EXCLUDE_FROM_ALL tools/cycle_demo.cpp)
target_include_directories(chat_cycle_leak PRIVATE tools)
target_compile_definitions(chat_cycle_leak PRIVATE CHAT_LEAKING_CYCLE)
target_link_libraries(chat_cycle_leak PRIVATE chat_warnings)

# --- Этап 5: программы, которые не должны собираться -----------------------
#
# Каждая — отдельная цель вне обычной сборки и тест, который пытается её
# собрать и проверяет, что сборка упала, причём по ожидаемой причине: вывод
# компилятора сверяется с образцом. Так «не компилируется» становится
# проверяемым утверждением, а не словами в README.
function(chat_expect_compile_failure name source expect)
    add_executable(${name} EXCLUDE_FROM_ALL ${source})
    target_link_libraries(${name} PRIVATE chat_core chat_warnings)
    add_test(NAME ${name}
             COMMAND ${CMAKE_COMMAND} -DBUILD_DIR=${CMAKE_BINARY_DIR} -DTARGET=${name}
                     "-DEXPECT=${expect}"
                     -P ${CMAKE_SOURCE_DIR}/cmake/expect_compile_failure.cmake)
endfunction()

# Конвейер над временным контейнером: ranges::find возвращает
# std::ranges::dangling вместо итератора.
chat_expect_compile_failure(chat_dangling_range_fail tests/compile_fail/dangling_range.cpp
                            "dangling")

# Одна и та же ошибка — имя комнаты числом — с концепцией и с enable_if.
# Сравнение диагностики — в docs/concepts.md.
chat_expect_compile_failure(chat_concept_diagnostics_fail tests/compile_fail/concept_name.cpp
                            "NameLike")
chat_expect_compile_failure(chat_enable_if_diagnostics_fail tests/compile_fail/enable_if_name.cpp
                            "enable_if")

# Этап 6: обработчик с параметром, который convert не умеет, — концепция
# CommandHandler отвергает его в строке регистрации.
chat_expect_compile_failure(chat_bad_handler_fail tests/compile_fail/bad_handler.cpp
                            "ArgumentsSupported")

# Звёздочка этапа 6: повтор имени в StaticRegistry — static_assert.
chat_expect_compile_failure(chat_duplicate_command_fail tests/compile_fail/duplicate_command.cpp
                            "duplicate command name")

# Домашнее задание этапа 5: модули. Включаются явно, -DCHAT_MODULES=ON:
# поддержка в CMake, Ninja и компиляторах всё ещё неровная, и обычная сборка
# от неё зависеть не должна. Что получилось и что нет — docs/modules.md.
option(CHAT_MODULES "Build the C++ modules experiment (stage 5 homework)" OFF)
if(CHAT_MODULES)
    add_library(chat_utf8_module)
    set_target_properties(chat_utf8_module PROPERTIES CXX_SCAN_FOR_MODULES ON)
    target_sources(chat_utf8_module PUBLIC FILE_SET CXX_MODULES FILES modules/chat.utf8.cppm)
    target_link_libraries(chat_utf8_module PRIVATE chat_warnings)
    add_executable(chat_modules_demo modules/demo.cpp)
    set_target_properties(chat_modules_demo PROPERTIES CXX_SCAN_FOR_MODULES ON)
    target_link_libraries(chat_modules_demo PRIVATE chat_utf8_module chat_warnings)
endif()
