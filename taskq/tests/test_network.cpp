#include "network_server.hpp"

namespace network_test {
namespace {

using namespace std::string_view_literals;

TEST_P(Network, ConnectionRefused) {
    launch({"producer"}, 500);
    check_error("connect");
}

TEST_P(Network, ConnectTimeout) {
    // В Linux в очередь listen(0) помещается одно соединение. Занимаем его
    // и не вызываем accept: следующий SYN останется без ответа до таймаута.
    server.listen(0);
    tcp::socket first(io);
    first.connect(server.local_endpoint());
    launch({"producer"}, 200);
    check_error("connect: timeout");
}

TEST_P(Network, BinaryJobFromStdin) {
    start({"producer"});
    asio::write(input, asio::buffer("A\0\r\nB"sv));
    input.close();
    expect_request("put 0 0 60 5\r\nA\0\r\nB\r\n"sv);
    send("INSERTED 7\r\n");
    ASSERT_EQ(wait(), 0);
    EXPECT_EQ(read_all(output), "INSERTED 7\n");
}

TEST_P(Network, ProducerTimeout) {
    start({"producer"}, 200);
    input.close();
    expect_request("put 0 0 60 0\r\n\r\n");
    check_error("read: timeout");
}

TEST_P(Network, LongPollThenSlowBinaryBody) {
    start({"worker"}, 400);
    expect_request("reserve\r\n");
    // Дольше срока чтения. Должны дождаться первой порции и лишь тогда
    // запустить таймер сборки кадра.
    std::this_thread::sleep_for(800ms);
    slow_reply("RESERVED 7 5\r\nA\0\r\nB\r\n"sv);
    expect_request("delete 7\r\n");
    send("DELETED\r\n");
    ASSERT_EQ(wait(), 0);
    EXPECT_EQ(read_all(output), "A\0\r\nB"sv);
    EXPECT_EQ(read_all(errors), "DELETED 7\n");
}

TEST_P(Network, HeaderWithoutBodyIsNeverAcknowledged) {
    start({"worker"});
    expect_request("reserve\r\n");
    send("RESERVED 7 5\r\n");
    peer.shutdown(tcp::socket::shutdown_send);
    check_error("truncated frame");
    char byte{};
    boost::system::error_code ec;
    EXPECT_EQ(peer.read_some(asio::buffer(&byte, 1), ec), 0u);
    EXPECT_EQ(ec, asio::error::eof);
}

TEST_P(Network, StalledBody) {
    start({"worker"}, 200);
    expect_request("reserve\r\n");
    send("RESERVED 7 5\r\nA");
    check_error("read: timeout");
}

INSTANTIATE_TEST_SUITE_P(Clients, Network, ::testing::Values(ASIO_CLIENT, POSIX_CLIENT),
                         [](const auto& variant) { return variant.index == 0 ? "Asio" : "Posix"; });

}  // namespace
}  // namespace network_test
