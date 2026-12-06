#include "connection.hpp"

#include <charconv>
#include <iostream>
#include <utility>

#include <type_traits>

namespace {
using namespace kvs;
using client::Connection;

void print_reply(const protocol::Message& reply) {
    std::visit(
        [](const auto& value) {
            using T = std::decay_t<decltype(value)>;
            if constexpr (std::is_same_v<T, protocol::Status>) {
                std::cout << value.text << '\n';
            } else if constexpr (std::is_same_v<T, protocol::ErrorReply>) {
                std::cerr << value.text << '\n';
            } else if constexpr (std::is_same_v<T, std::int64_t>) {
                std::cout << value << '\n';
            } else if constexpr (std::is_same_v<T, protocol::Bulk>) {
                if (value.bytes) {
                    std::cout << *value.bytes << '\n';
                } else {
                    std::cout << "(nil)\n";
                }
            } else {
                if (!value) {
                    std::cout << "(nil array)\n";
                    return;
                }
                std::cout << "[\n";
                for (const auto& item : *value) {
                    print_reply(item);
                }
                std::cout << "]\n";
            }
        },
        reply.value);
}

int run(Connection& connection, int count, char** args) {
    // Границы аргументов уже определила оболочка. Пробел в значении
    // остаётся внутри одной bulk-строки.
    protocol::Message::Array command;
    for (int i = 0; i < count; ++i) {
        command.push_back({protocol::Bulk{args[i]}});
    }
    connection.send({std::optional{std::move(command)}});
    auto reply = connection.receive();
    print_reply(reply);
    return std::holds_alternative<protocol::ErrorReply>(reply.value) ? 1 : 0;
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
        if (argc < 4) {
            std::cerr << "usage: kvs_client [--timeout-ms=N] HOST PORT COMMAND [ARG ...]\n";
            return 2;
        }
        Connection connection(argv[1], argv[2], client::Timeout(ms));
        return run(connection, argc - 3, argv + 3);
    } catch (const std::exception& e) {
        std::cerr << "client: " << e.what() << '\n';
        return 1;
    }
}
