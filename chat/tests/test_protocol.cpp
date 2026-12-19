#include "chat/protocol.hpp"

#include <gtest/gtest.h>
#include <random>
#include <string_view>

namespace {
using namespace chat::protocol;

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

TEST(Irc, RegistrationRoomAndDelivery) {
    check_wire({"", "NICK", {"student"}}, "NICK student\r\n");
    check_wire({"", "USER", {"student", "0", "*", "Real Name"}}, "USER student 0 * :Real Name\r\n");
    check_wire({"", "JOIN", {"#lab"}}, "JOIN #lab\r\n");
    check_wire({"", "PRIVMSG", {"#lab", "hello"}}, "PRIVMSG #lab :hello\r\n");
    check_wire({"", "NOTICE", {"#lab", "notice"}}, "NOTICE #lab :notice\r\n");
    check_wire({"", "PRIVMSG", {"#lab", ":ok:"}}, "PRIVMSG #lab ::ok:\r\n");
    check_wire({"", "PART", {"#lab", ""}}, "PART #lab :\r\n");
    check_wire({"", "QUIT", {}}, "QUIT\r\n");
    check_wire(
        {"lab.example", "001", {"student", "Welcome to the Internet Relay Network student!~student@127.0.0.1"}},
        ":lab.example 001 student :Welcome to the Internet Relay Network student!~student@127.0.0.1\r\n");
    for (const auto* code : {"002", "003", "004", "421", "433", "461"}) {
        check_wire({"lab.example", code, {"student", "reply text"}},
                   std::string(":lab.example ") + code + " student :reply text\r\n");
    }
}

TEST(Irc, LineAndParameterBoundaries) {
    const std::string text(498, 'a');
    check_wire({"", "PRIVMSG", {"#r", text}}, "PRIVMSG #r :" + text + "\r\n");
    EXPECT_FALSE(encode({"", "PRIVMSG", {"#r", text + "xy"}}));
    EXPECT_FALSE(decode(std::string(511, 'a')));
    EXPECT_FALSE(decode(std::string("QUIT\0x\r\n", 8)));
    for (auto bad :
         {"\r\n", ": CMD\r\n", "12 X\r\n", "QUIT\n", "QUIT\rx", "CMD a b c d e f g h i j k l m n o p\r\n"}) {
        EXPECT_FALSE(decode(bad));
    }
    EXPECT_FALSE(encode({"", "JOIN", {"#r\r\nQUIT"}}));
    EXPECT_FALSE(encode({"", "JOIN", {"a b", "c"}}));
    EXPECT_EQ(decode(":nick JOIN :#lab\r\n").value()->message.params.front(), "#lab");
}

TEST(Irc, OptionalColonFitsAtTheExactLimit) {
    const std::string word(499, 'x');
    check_wire({"", "PRIVMSG", {"#r", word}}, "PRIVMSG #r " + word + "\r\n");
    std::string utf8;
    for (int i = 0; i < 249; ++i) {
        utf8 += "я";
    }
    check_wire({"", "PRIVMSG", {"#r", utf8}}, "PRIVMSG #r :" + utf8 + "\r\n");
}
}  // namespace
