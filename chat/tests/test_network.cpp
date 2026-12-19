#include "network_server.hpp"

namespace network_test {
namespace {

using namespace std::string_view_literals;

TEST_P(Network, ConnectionRefused) {
    launch({"alice"}, 500);
    check_error("connect");
}

TEST_P(Network, ConnectTimeout) {
    // В Linux в очередь listen(0) помещается одно соединение. Занимаем его
    // и не вызываем accept: следующий SYN останется без ответа до таймаута.
    server.listen(0);
    tcp::socket first(io);
    first.connect(server.local_endpoint());
    launch({"alice"}, 200);
    check_error("connect: timeout");
}

constexpr auto login = "NICK alice\r\nUSER alice 0 * alice\r\n"sv;

TEST_P(Network, SlowWelcomeAndCoalescedMessages) {
    start({"alice"});
    expect_request(login);
    slow_reply(":server 001 alice :Hello alice\r\n");
    asio::write(input, asio::buffer("JOIN #lab\n"sv));
    expect_request("JOIN #lab\r\n");
    // В stdin пока ничего нет. PONG доказывает, что приём не ждёт ввода
    // и поток уже прошёл обе склеенные строки с сообщениями.
    send(":bob PRIVMSG #lab :one\r\n:bob PRIVMSG #lab :two\r\nPING abc\r\n");
    expect_request("PONG abc\r\n");
    asio::write(input, asio::buffer("QUIT\n"sv));
    expect_request("QUIT\r\n");
    ASSERT_EQ(wait(), 0);
    EXPECT_NE(read_all(output).find(":one\n:bob PRIVMSG #lab :two\n"), std::string::npos);
}

TEST_P(Network, TruncatedLineWithOpenInput) {
    start({"alice"});
    expect_request(login);
    send(":server 001 alice :Hello\r\n:bob PRIVMSG #lab :partial\r");
    peer.shutdown(tcp::socket::shutdown_send);
    check_error("truncated frame");
}

TEST_P(Network, RegistrationTimeout) {
    start({"alice"}, 200);
    expect_request(login);
    check_error("read: timeout");
}

INSTANTIATE_TEST_SUITE_P(Clients, Network, ::testing::Values(ASIO_CLIENT, POSIX_CLIENT),
                         [](const auto& variant) { return variant.index == 0 ? "Asio" : "Posix"; });

}  // namespace
}  // namespace network_test
