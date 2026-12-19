#include "connection.hpp"

#include <charconv>
#include <iostream>
#include <utility>

namespace {
using namespace taskq;
using client::Connection;

int run(Connection& connection, std::string_view mode) {
    if (mode == "producer") {
        // 65536-й байт нужен только для обнаружения превышения лимита.
        std::string body(65536, '\0');
        std::cin.read(body.data(), body.size());
        if (std::cin.bad()) {
            throw std::runtime_error("cannot read job");
        }
        body.resize(std::cin.gcount());
        connection.send({"put", {0, 0, 60}, std::move(body)});
        auto result = connection.receive();
        if (result.verb != "INSERTED") {
            throw std::runtime_error("put: " + result.verb);
        }
        std::cout << "INSERTED " << result.numbers.front() << '\n';
        return 0;
    }

    connection.send({"reserve", {}, {}});
    // Очередь может пустовать часами. После первого байта ответа уже
    // действует обычный срок на весь кадр, включая двоичное тело.
    auto job = connection.receive(true);
    if (job.verb != "RESERVED") {
        throw std::runtime_error("reserve: " + job.verb);
    }
    auto id = job.numbers.front();
    std::cout.write(job.body->data(), job.body->size()).flush();
    if (!std::cout) {
        throw std::runtime_error("cannot write job");
    }
    // Подтверждаем только после успешной выдачи всего тела. Служебный
    // ответ идёт в stderr: stdout можно напрямую перенаправить в файл.
    connection.send({"delete", {id}, {}});
    auto result = connection.receive();
    if (result.verb != "DELETED") {
        throw std::runtime_error("delete: " + result.verb);
    }
    std::cerr << "DELETED " << id << '\n';
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    try {
        int ms = 5000;
        if (argc > 1 && std::string_view(argv[1]).starts_with("--timeout-ms=")) {
            auto value = std::string_view(argv[1]).substr(13);
            auto [end, ec] = std::from_chars(value.data(), value.data() + value.size(), ms);
            if (ec != std::errc{} || end != value.data() + value.size() || ms <= 0) {
                throw std::runtime_error("invalid timeout");
            }
            ++argv;
            --argc;
        }
        if (argc != 4 || (std::string_view(argv[3]) != "producer" && std::string_view(argv[3]) != "worker")) {
            std::cerr << "usage: taskq_client [--timeout-ms=N] HOST PORT producer|worker\n";
            return 2;
        }
        Connection connection(argv[1], argv[2], client::Timeout(ms));
        return run(connection, std::string_view(argv[3]));
    } catch (const std::exception& e) {
        std::cerr << "client: " << e.what() << '\n';
        return 1;
    }
}
