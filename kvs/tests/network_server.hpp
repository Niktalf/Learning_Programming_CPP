#pragma once

#include <poll.h>
#include <sys/wait.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <initializer_list>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <vector>

#include <boost/asio.hpp>
#include <gtest/gtest.h>

namespace network_test {

namespace asio = boost::asio;
using tcp = asio::ip::tcp;
using namespace std::chrono_literals;

// Два запуска каждого сценария. Путь к клиенту передаёт CMake, поэтому
// тест можно запускать из любого каталога.
class Network : public ::testing::TestWithParam<const char*> {
protected:
    asio::io_context io;
    tcp::acceptor server{io};
    tcp::socket peer{io};
    asio::writable_pipe input{io};
    asio::readable_pipe output{io};
    asio::readable_pipe errors{io};

    void SetUp() override {
        // Нулевой порт выбирает ядро. Для теста отказа оставляем сокет
        // привязанным к адресу, но ещё не слушающим.
        server.open(tcp::v4());
        server.bind({asio::ip::address_v4::loopback(), 0});
    }

    void TearDown() override {
        // Если проверка оборвалась до wait(), забираем и зависшего клиента.
        if (pid_ > 0) {
            ::kill(pid_, SIGKILL);
            while (::waitpid(pid_, nullptr, 0) < 0 && errno == EINTR) {}
        }
    }

    void start(std::initializer_list<const char*> args, int timeout_ms = 1500) {
        server.listen();
        launch(args, timeout_ms);
        wait_readable(server.native_handle());
        server.accept(peer);
    }

    void launch(std::initializer_list<const char*> args, int timeout_ms) {
        std::vector<std::string> words{GetParam(), "--timeout-ms=" + std::to_string(timeout_ms),
                                       "127.0.0.1", std::to_string(server.local_endpoint().port())};
        words.insert(words.end(), args.begin(), args.end());
        std::vector<char*> argv;
        for (auto& word : words) {
            argv.push_back(word.data());
        }
        argv.push_back(nullptr);

        asio::readable_pipe child_in(io);
        asio::writable_pipe child_out(io), child_err(io);
        asio::connect_pipe(child_in, input);
        asio::connect_pipe(output, child_out);
        asio::connect_pipe(errors, child_err);

        pid_ = ::fork();
        if (pid_ < 0) {
            throw std::system_error(errno, std::generic_category(), "fork");
        }
        if (pid_ == 0) {
            if (::dup2(child_in.native_handle(), STDIN_FILENO) < 0 ||
                ::dup2(child_out.native_handle(), STDOUT_FILENO) < 0 ||
                ::dup2(child_err.native_handle(), STDERR_FILENO) < 0) {
                ::_exit(126);
            }
            // Иначе дочерний процесс сам удержит пишущий конец stdin,
            // и даже после input.close() заказчик не увидит конец файла.
            if (::close_range(3, ~0U, 0) != 0) {
                ::_exit(126);
            }
            ::execv(argv.front(), argv.data());
            ::_exit(127);
        }
    }

    void expect_request(std::string_view expected) {
        std::string actual(expected.size(), '\0');
        std::size_t used = 0;
        while (used < actual.size()) {
            wait_readable(peer.native_handle());
            used += peer.read_some(asio::buffer(actual.data() + used, actual.size() - used));
        }
        EXPECT_EQ(actual, expected);
    }

    void send(std::string_view bytes) {
        asio::write(peer, asio::buffer(bytes));
    }

    void slow_reply(std::string_view bytes) {
        for (char byte : bytes) {
            asio::write(peer, asio::buffer(&byte, 1));
            std::this_thread::sleep_for(3ms);
        }
    }

    void check_error(std::string_view reason) {
        EXPECT_EQ(wait(), 1);
        auto message = read_all(errors);
        EXPECT_NE(message.find(reason), std::string::npos) << message;
    }

    int wait() {
        const auto deadline = std::chrono::steady_clock::now() + 4s;
        while (std::chrono::steady_clock::now() < deadline) {
            int status{};
            auto result = ::waitpid(pid_, &status, WNOHANG);
            if (result == pid_) {
                pid_ = -1;
                if (!WIFEXITED(status)) {
                    throw std::runtime_error("client terminated by signal");
                }
                return WEXITSTATUS(status);
            }
            if (result < 0 && errno != EINTR) {
                throw std::system_error(errno, std::generic_category(), "waitpid");
            }
            std::this_thread::sleep_for(5ms);
        }
        throw std::runtime_error("client did not exit");
    }

    static std::string read_all(asio::readable_pipe& pipe) {
        std::string result;
        std::array<char, 1024> bytes;
        boost::system::error_code ec;
        while (!ec) {
            auto n = pipe.read_some(asio::buffer(bytes), ec);
            result.append(bytes.data(), n);
        }
        if (ec != asio::error::eof) {
            throw boost::system::system_error(ec);
        }
        return result;
    }

private:
    pid_t pid_ = -1;

    static void wait_readable(int fd) {
        pollfd request{fd, POLLIN, 0};
        if (::poll(&request, 1, 4000) <= 0) {
            throw std::runtime_error("test server timed out waiting for client");
        }
    }
};

}  // namespace network_test
