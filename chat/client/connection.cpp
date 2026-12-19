#include "connection.hpp"

#include <poll.h>
#include <sys/socket.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <limits>
#include <system_error>
#include <utility>

#ifdef CLIENT_POSIX
#include "posix_socket.hpp"
#else
#include "asio_socket.hpp"
#endif

namespace chat::client {

void wait_ready(int fd, short events, Clock::time_point deadline, const char* operation) {
    pollfd request{fd, events, 0};
    for (;;) {
        int ms = -1;
        if (deadline != Clock::time_point::max()) {
            auto left = std::chrono::ceil<Timeout>(deadline - Clock::now()).count();
            if (left <= 0) {
                throw std::runtime_error(std::string(operation) + ": timeout");
            }
            ms = static_cast<int>(std::min<decltype(left)>(left, std::numeric_limits<int>::max()));
        }
        int ready = ::poll(&request, 1, ms);
        if (ready > 0) {
            // POLLHUP может прийти вместе с последними байтами. Их заберёт recv.
            return;
        }
        if (ready < 0 && errno != EINTR) {
            throw std::system_error(errno, std::generic_category(), "poll");
        }
    }
}

Connection::Connection(const char* host, const char* port, Timeout timeout)
    : socket_(std::make_unique<Socket>(host, port, timeout)), timeout_(timeout) {}

Connection::~Connection() = default;

void Connection::stop() {
    // Разбудить чтение в другом потоке. Дескриптор закрываем только после join.
    ::shutdown(socket_->fd(), SHUT_RDWR);
}

void Connection::send(const protocol::Message& message) {
    auto wire = protocol::encode(message);
    if (!wire) {
        throw std::runtime_error("encode: " + wire.error());
    }
    socket_->write_all(*wire, Clock::now() + timeout_);
}

protocol::Message Connection::receive(bool wait_for_event) {
    auto deadline = wait_for_event && input_.empty() ? Clock::time_point::max() : Clock::now() + timeout_;
    std::array<char, 8192> bytes;
    for (;;) {
        // Второй кадр уже мог прийти с первым. Сначала разбираем накопленное.
        auto decoded = protocol::decode(input_);
        if (!decoded) {
            throw std::runtime_error("protocol: " + decoded.error());
        }
        if (*decoded) {
            auto& frame = decoded->value();
            input_.erase(0, frame.consumed);
            return std::move(frame.message);
        }
        auto count = socket_->read_some(bytes, deadline);
        if (count == 0) {
            throw std::runtime_error(input_.empty() ? "peer closed connection" : "protocol: truncated frame");
        }
        if (deadline == Clock::time_point::max()) {
            deadline = Clock::now() + timeout_;
        }
        input_.append(bytes.data(), count);
    }
}

}  // namespace chat::client
