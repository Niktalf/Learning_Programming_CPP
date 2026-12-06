#include "network_server.hpp"

namespace network_test {
namespace {

using namespace std::string_view_literals;

TEST_P(Network, ConnectionRefused) {
    launch({"GET", "a b"}, 500);
    check_error("connect");
}

TEST_P(Network, ConnectTimeout) {
    // В Linux в очередь listen(0) помещается одно соединение. Занимаем его
    // и не вызываем accept: следующий SYN останется без ответа до таймаута.
    server.listen(0);
    tcp::socket first(io);
    first.connect(server.local_endpoint());
    launch({"GET", "a b"}, 200);
    check_error("connect: timeout");
}

constexpr auto get_request = "*2\r\n$3\r\nGET\r\n$3\r\na b\r\n"sv;

TEST_P(Network, SlowBinaryReply) {
    start({"GET", "a b"});
    expect_request(get_request);
    // Внутренний CRLF входит в пять байтов значения.
    slow_reply("$5\r\nA\0\r\nB\r\n"sv);
    ASSERT_EQ(wait(), 0);
    EXPECT_EQ(read_all(output), "A\0\r\nB\n"sv);
}

TEST_P(Network, TruncatedBulk) {
    start({"GET", "a b"});
    expect_request(get_request);
    send("$3\r\nab");
    peer.shutdown(tcp::socket::shutdown_send);
    check_error("truncated frame");
}

TEST_P(Network, ReadTimeout) {
    start({"GET", "a b"}, 200);
    expect_request(get_request);
    check_error("read: timeout");
}

INSTANTIATE_TEST_SUITE_P(Clients, Network, ::testing::Values(ASIO_CLIENT, POSIX_CLIENT),
                         [](const auto& variant) { return variant.index == 0 ? "Asio" : "Posix"; });

}  // namespace
}  // namespace network_test
