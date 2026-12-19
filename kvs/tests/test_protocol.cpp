#include "kvs/protocol.hpp"

#include <gtest/gtest.h>
#include <random>
#include <string_view>

namespace {
using namespace kvs::protocol;

// Имитируем чтение из потока. До последнего фрагмента результат — ожидание.
// После готового сообщения вызывающий удаляет ровно consumed байт.
void check_wire(const Message& message, const std::string& wire) {
    auto encoded = encode(message);
    ASSERT_TRUE(encoded.has_value());
    EXPECT_EQ(*encoded, wire);
    for (int step : {1, 2, 0}) {
        std::mt19937 random(13);
        std::string buffer;
        while (buffer.size() < wire.size()) {
            const std::size_t count = step == 0 ? 1 + random() % 9 : static_cast<std::size_t>(step);
            buffer.append(wire, buffer.size(), count);
            auto next = decode(buffer);
            ASSERT_TRUE(next.has_value()) << buffer.size();
            if (buffer.size() < wire.size()) {
                ASSERT_FALSE(next->has_value()) << buffer.size();
            } else {
                ASSERT_TRUE(next->has_value());
                EXPECT_EQ(next->value().message, message);
                EXPECT_EQ(next->value().consumed, buffer.size());
            }
        }
    }
    const auto stream = wire + wire;
    auto first = decode(stream);
    ASSERT_TRUE(first && *first);
    EXPECT_EQ(first->value().message, message);
    ASSERT_EQ(first->value().consumed, wire.size());
    auto second = decode(std::string_view(stream).substr(first->value().consumed));
    ASSERT_TRUE(second && *second);
    EXPECT_EQ(second->value().message, message);
    EXPECT_EQ(second->value().consumed, wire.size());
}

TEST(Resp, RedisConversationAndTypedReplies) {
    const auto bulk = [](std::string s) { return Message{Bulk{std::move(s)}}; };
    Message get{std::optional{Message::Array{bulk("GET"), bulk("course")}}};
    check_wire(get, "*2\r\n$3\r\nGET\r\n$6\r\ncourse\r\n");
    check_wire(bulk("abc"), "$3\r\nabc\r\n");
    check_wire(Message{Status{"OK"}}, "+OK\r\n");
    check_wire(Message{ErrorReply{"ERR unknown command"}}, "-ERR unknown command\r\n");
    check_wire(bulk("42"), "$2\r\n42\r\n");
    check_wire(Message{std::int64_t{-42}}, ":-42\r\n");
    check_wire(Message{Bulk{}}, "$-1\r\n");
    check_wire(bulk(""), "$0\r\n\r\n");
    check_wire(Message{std::optional<Message::Array>{}}, "*-1\r\n");
    Message empty{std::optional{Message::Array{}}};
    check_wire(empty, "*0\r\n");
    Message nested{std::optional{Message::Array{empty, bulk(std::string("A\0\r\n", 4))}}};
    check_wire(nested, std::string("*2\r\n*0\r\n$4\r\nA\0\r\n\r\n", 18));
}

TEST(Resp, RejectsBrokenFramesAndExcessiveSizes) {
    for (auto bad : {"!\r\n", "+x\n", "+x\r!", "$-2\r\n", ":+-2\r\n", ":9223372036854775808\r\n", "$1\r\nx!",
                     "*4097\r\n", "$1048577\r\n", "*2\r\n+ok\r\n??"}) {
        EXPECT_FALSE(decode(bad)) << bad;
    }
    std::string nested;
    for (int i = 0; i < 32; ++i) {
        nested += "*1\r\n";
    }
    EXPECT_TRUE(decode(nested + ":0\r\n").value().has_value());
    EXPECT_FALSE(decode("*1\r\n" + nested + ":0\r\n"));
    EXPECT_FALSE(encode(Message{Status{"bad\rline"}}));
    EXPECT_FALSE(encode(Message{ErrorReply{std::string(4097, 'x')}}));
    EXPECT_FALSE(decode("+" + std::string(4097, 'x')));
    EXPECT_EQ(std::get<std::int64_t>(decode(":+42\r\n").value()->message.value), 42);
}

TEST(Resp, DamageBetweenTwoFramesIsReportedAtItsOwnBoundary) {
    std::string_view stream = "+OK\r\n?\r\n:1\r\n";
    auto first = decode(stream);
    ASSERT_TRUE(first && *first);
    stream.remove_prefix(first->value().consumed);
    EXPECT_FALSE(decode(stream));
}

TEST(Resp, LimitsApplyToOneFrame) {
    const std::string body(1 << 20, 'x');
    const std::string bulk = "$1048576\r\n" + body + "\r\n";
    auto frame = decode(bulk + bulk);
    ASSERT_TRUE(frame && *frame);
    EXPECT_EQ(frame->value().consumed, bulk.size());
    EXPECT_FALSE(decode("*4\r\n" + bulk + bulk + bulk + bulk));
    const Message element{Bulk{body}};
    EXPECT_FALSE(encode(Message{std::optional{Message::Array(4, element)}}));
}
}  // namespace
