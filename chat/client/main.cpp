#include "connection.hpp"

#include <charconv>
#include <iostream>
#include <utility>

#include <atomic>
#include <cerrno>
#include <mutex>
#include <poll.h>
#include <termios.h>
#include <thread>
#include <unistd.h>

namespace {
using namespace chat;
using client::Connection;

// В терминале эхо обычно рисует ядро. Чтобы приходящее сообщение не
// разорвало набираемую строку, рисуем её и сообщения под одним мьютексом.
class Console {
  public:
    Console() {
        if (!::isatty(STDIN_FILENO) || !::isatty(STDOUT_FILENO)) {
            return;
        }
        if (::tcgetattr(STDIN_FILENO, &saved_) < 0) {
            throw std::runtime_error("tcgetattr failed");
        }
        auto mode = saved_;
        mode.c_lflag &= ~(ECHO | ICANON | ISIG);
        mode.c_cc[VMIN] = 1;
        mode.c_cc[VTIME] = 0;
        if (::tcsetattr(STDIN_FILENO, TCSANOW, &mode) < 0) {
            throw std::runtime_error("tcsetattr failed");
        }
        interactive_ = true;
        redraw();
    }

    ~Console() {
        if (interactive_) {
            ::tcsetattr(STDIN_FILENO, TCSANOW, &saved_);
            std::cout << '\n';
        }
    }

    void display(const protocol::Message& message) {
        auto line = protocol::encode(message).value();
        line.resize(line.size() - 2);
        std::lock_guard lock(mutex_);
        if (interactive_) {
            std::cout << "\r\033[2K";
        }
        for (unsigned char c : line) {
            std::cout.put(c < 32 || c == 127 ? '?' : c);
        }
        std::cout << '\n' << std::flush;
        redraw();
    }

    std::optional<std::string> type(char c) {
        std::lock_guard lock(mutex_);
        if (c == '\n') {
            if (interactive_) {
                std::cout << '\n';
            }
            auto line = std::exchange(input_, {});
            redraw();
            return line;
        }
        if (interactive_ && (c == 127 || c == '\b')) {
            while (!input_.empty()) {
                auto byte = static_cast<unsigned char>(input_.back());
                input_.pop_back();
                if ((byte & 0xc0) != 0x80) {
                    break;
                }
            }
        } else if (static_cast<unsigned char>(c) >= 32) {
            if (input_.size() == 510) {
                throw std::runtime_error("IRC line too long");
            }
            input_ += c;
        }
        redraw();
        return std::nullopt;
    }

private:
    void redraw() {
        if (interactive_) {
            std::cout << "\r\033[2K> " << input_ << std::flush;
        }
    }
    bool interactive_ = false;
    termios saved_{};
    std::mutex mutex_;
    std::string input_;
};

int run(Connection& connection, const char* nick) {
    Console console;
    connection.send({"", "NICK", {nick}});
    connection.send({"", "USER", {nick, "0", "*", nick}});

    std::mutex writer;
    auto send = [&](const protocol::Message& message) {
        std::lock_guard lock(writer);
        connection.send(message);
    };
    // Пока сервер не прислал приветствие, молчание ограничено таймаутом.
    // После регистрации между двумя сообщениями может пройти и час.
    auto receive = [&](bool registered) {
        auto message = connection.receive(registered);
        if (message.command == "PING") {
            send({"", "PONG", message.params});
        } else {
            console.display(message);
        }
        if (message.command == "ERROR" || (!registered && message.command.starts_with('4'))) {
            throw std::runtime_error("IRC session rejected");
        }
        return message.command;
    };
    while (receive(false) != "001") {
        // До 001 сервер может прислать NOTICE или PING.
    }
    std::atomic<bool> leaving = false;
    std::atomic<bool> done = false;
    std::exception_ptr failure;
    std::jthread reader([&](std::stop_token stop) {
        try {
            while (!stop.stop_requested()) {
                receive(true);
            }
        } catch (...) {
            if (!stop.stop_requested() && !leaving) {
                failure = std::current_exception();
            }
        }
        done = true;
    });

    // getline может навсегда остаться на stdin после закрытия соединения.
    // Короткий poll позволяет увидеть завершение читателя и выйти без Enter.
    auto finish = [&] {
        reader.request_stop();
        connection.stop();
        reader.join();
    };
    try {
        bool quit = false;
        while (!done && !quit) {
            pollfd input{STDIN_FILENO, POLLIN, 0};
            int rc = ::poll(&input, 1, 50);
            if (rc == 0 || (rc < 0 && errno == EINTR)) {
                continue;
            }
            if (rc < 0) {
                throw std::runtime_error("stdin poll failed");
            }
            char data[512];
            auto n = ::read(STDIN_FILENO, data, sizeof(data));
            if (n < 0 && errno == EINTR) {
                continue;
            }
            if (n < 0) {
                throw std::runtime_error("stdin read failed");
            }
            if (n == 0) {
                leaving = true;
                send({"", "QUIT", {}});
                break;
            }
            for (ssize_t i = 0; i < n; ++i) {
                if (data[i] == 3 || data[i] == 4) {
                    leaving = true;
                    send({"", "QUIT", {}});
                    quit = true;
                    break;
                }
                auto line = console.type(data[i]);
                if (!line || line->empty()) {
                    continue;
                }
                auto decoded = protocol::decode(*line + "\r\n");
                if (!decoded || !*decoded || !decoded->value().message.source.empty()) {
                    throw std::runtime_error("invalid IRC input");
                }
                const auto& command = decoded->value().message;
                leaving = command.command == "QUIT";
                send(command);
                if (leaving) {
                    quit = true;
                    break;
                }
            }
        }
    } catch (...) {
        finish();
        throw;
    }
    finish();
    if (failure) {
        std::rethrow_exception(failure);
    }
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
        if (argc != 4) {
            std::cerr << "usage: chat_client [--timeout-ms=N] HOST PORT NICK\n";
            return 2;
        }
        Connection connection(argv[1], argv[2], client::Timeout(ms));
        return run(connection, argv[3]);
    } catch (const std::exception& e) {
        std::cerr << "client: " << e.what() << '\n';
        return 1;
    }
}
