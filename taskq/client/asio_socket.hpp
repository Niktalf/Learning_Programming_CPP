#pragma once

#include "connection.hpp"

#include <poll.h>
#include <boost/asio.hpp>
#include <span>
#include <system_error>

namespace taskq::client {
namespace asio = boost::asio;
using tcp = asio::ip::tcp;

struct Connection::Socket {
    asio::io_context io;
    tcp::socket socket{io};

    Socket(const char* host, const char* port, Timeout timeout) {
        // Без адресов продолжать негде: бросающая перегрузка resolve передаёт
        // ошибку на границу программы. Ошибки отдельных попыток connect
        // приходят как error_code: Asio может перейти к следующему адресу.
        tcp::resolver resolver(io);
        auto endpoints = resolver.resolve(host, port);
        boost::system::error_code result;
        bool finished = false;
        asio::async_connect(socket, endpoints, [&](auto ec, const tcp::endpoint&) {
            result = ec;
            finished = true;
        });
        // Обработчик вызывается этим же потоком только внутри run_for.
        io.run_for(timeout);
        if (!finished) {
            boost::system::error_code ignored;
            socket.close(ignored);
            throw std::runtime_error("connect: timeout");
        }
        if (result) {
            throw boost::system::system_error(result, "connect");
        }
        socket.non_blocking(true);
    }

    int fd() {
        return socket.native_handle();
    }

    void write_all(std::string_view wire, Clock::time_point deadline) {
        while (!wire.empty()) {
            wait_ready(fd(), POLLOUT, deadline, "write");
            boost::system::error_code ec;
            // write уже вызывает write_some в цикле. При заполнении буфера
            // часть байтов могла уйти до would_block. Повторяем только хвост.
            auto count = asio::write(socket, asio::buffer(wire), ec);
            wire.remove_prefix(count);
            if (ec && ec != asio::error::would_block && ec != asio::error::try_again) {
                throw boost::system::system_error(ec, "write");
            }
        }
    }

    std::size_t read_some(std::span<char> buffer, Clock::time_point deadline) {
        for (;;) {
            wait_ready(fd(), POLLIN, deadline, "read");
            boost::system::error_code ec;
            auto n = socket.read_some(asio::buffer(buffer.data(), buffer.size()), ec);
            if (ec == asio::error::eof) {
                return 0;
            }
            if (ec == asio::error::would_block || ec == asio::error::try_again) {
                continue;
            }
            if (ec) {
                throw boost::system::system_error(ec, "read");
            }
            return n;
        }
    }
};

}  // namespace taskq::client
