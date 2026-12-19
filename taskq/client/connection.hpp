#pragma once

#include <chrono>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>

#include "taskq/protocol.hpp"

namespace taskq::client {

using Clock = std::chrono::steady_clock;
using Timeout = std::chrono::milliseconds;

// Сокет и накопленные данные живут столько же, сколько соединение.
class Connection {
public:
    Connection(const char* host, const char* port, Timeout timeout);
    ~Connection();
    void send(const protocol::Message& message);
    // Ожидание первого байта без срока нужно для рассылки и долгого опроса.
    protocol::Message receive(bool wait_for_event = false);

private:
    struct Socket;
    std::unique_ptr<Socket> socket_;
    Timeout timeout_;
    std::string input_;
};

void wait_ready(int fd, short events, Clock::time_point deadline, const char* operation);

}  // namespace taskq::client
