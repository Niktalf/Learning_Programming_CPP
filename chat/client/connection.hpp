#pragma once

#include <chrono>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>

#include "chat/protocol.hpp"

namespace chat::client {

using Clock = std::chrono::steady_clock;
using Timeout = std::chrono::milliseconds;

// Один читатель и один писатель. Входной буфер принадлежит только читателю.
class Connection {
public:
    Connection(const char* host, const char* port, Timeout timeout);
    ~Connection();
    void send(const protocol::Message& message);
    // Ожидание первого байта без срока нужно для рассылки и долгого опроса.
    protocol::Message receive(bool wait_for_event = false);
    void stop();

private:
    struct Socket;
    std::unique_ptr<Socket> socket_;
    Timeout timeout_;
    std::string input_;
};

void wait_ready(int fd, short events, Clock::time_point deadline, const char* operation);

}  // namespace chat::client
