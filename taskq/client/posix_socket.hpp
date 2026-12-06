#pragma once

#include "connection.hpp"

#include <poll.h>
#include <cerrno>
#include <netdb.h>
#include <sys/socket.h>
#include <span>
#include <system_error>
#include <unistd.h>

namespace taskq::client {
struct Connection::Socket {
    int descriptor = -1;

    Socket(const char* host, const char* port, Timeout timeout) {
        addrinfo hints{};
        hints.ai_socktype = SOCK_STREAM;
        addrinfo* addresses = nullptr;
        int rc = ::getaddrinfo(host, port, &hints, &addresses);
        if (rc != 0) {
            throw std::runtime_error(std::string("resolve: ") + ::gai_strerror(rc));
        }
        std::unique_ptr<addrinfo, decltype(&::freeaddrinfo)> owner(addresses, ::freeaddrinfo);

        const auto deadline = Clock::now() + timeout;
        int error = EHOSTUNREACH;
        for (auto* addr = addresses; addr; addr = addr->ai_next) {
            int candidate =
                ::socket(addr->ai_family, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, addr->ai_protocol);
            if (candidate < 0) {
                error = errno;
                continue;
            }
            // У ещё не созданного Socket деструктор при исключении не вызовут.
            // До успешного connect за временный дескриптор отвечает candidate.
            int status = ::connect(candidate, addr->ai_addr, addr->ai_addrlen);
            error = status == 0 ? 0 : errno;
            if (error == EINPROGRESS) {
                try {
                    wait_ready(candidate, POLLOUT, deadline, "connect");
                } catch (...) {
                    ::close(candidate);
                    throw;
                }
                // Готовность к записи приходит и при отказе в соединении.
                socklen_t size = sizeof(error);
                if (::getsockopt(candidate, SOL_SOCKET, SO_ERROR, &error, &size) < 0) {
                    error = errno;
                }
            }
            if (error == 0) {
                descriptor = candidate;
                return;
            }
            ::close(candidate);
        }
        throw std::system_error(error, std::generic_category(), "connect");
    }

    ~Socket() {
        ::close(descriptor);
    }
    Socket(const Socket&) = delete;
    Socket& operator=(const Socket&) = delete;
    int fd() const {
        return descriptor;
    }

    void write_all(std::string_view wire, Clock::time_point deadline) {
        while (!wire.empty()) {
            wait_ready(fd(), POLLOUT, deadline, "write");
            auto n = ::send(fd(), wire.data(), wire.size(), MSG_NOSIGNAL);
            if (n < 0) {
                if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) {
                    continue;
                }
                throw std::system_error(errno, std::generic_category(), "send");
            }
            if (n == 0) {
                throw std::runtime_error("send: no progress");
            }
            wire.remove_prefix(static_cast<std::size_t>(n));
        }
    }

    std::size_t read_some(std::span<char> buffer, Clock::time_point deadline) {
        for (;;) {
            wait_ready(fd(), POLLIN, deadline, "read");
            auto n = ::recv(fd(), buffer.data(), buffer.size(), 0);
            if (n >= 0) {
                return static_cast<std::size_t>(n);
            }
            if (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK) {
                throw std::system_error(errno, std::generic_category(), "recv");
            }
        }
    }
};

}  // namespace taskq::client
