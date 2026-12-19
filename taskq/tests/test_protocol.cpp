#include "taskq/protocol.hpp"

#include <gtest/gtest.h>
#include <random>
#include <string_view>

namespace {
using namespace taskq::protocol;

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

TEST(Beanstalk, ProducerWorkerAndBinaryBody) {
    const std::string body("A\0\r\nB", 5);
    check_wire({"put", {0, 0, 60}, body}, "put 0 0 60 5\r\n" + body + "\r\n");
    check_wire({"put", {1, 2, 3}, std::string{}}, "put 1 2 3 0\r\n\r\n");
    check_wire({"INSERTED", {1}, {}}, "INSERTED 1\r\n");
    check_wire({"reserve", {}, {}}, "reserve\r\n");
    check_wire({"reserve-with-timeout", {1}, {}}, "reserve-with-timeout 1\r\n");
    check_wire({"RESERVED", {1}, body}, "RESERVED 1 5\r\n" + body + "\r\n");
    check_wire({"delete", {1}, {}}, "delete 1\r\n");
    check_wire({"release", {1, 2, 3}, {}}, "release 1 2 3\r\n");
    check_wire({"bury", {1, 2}, {}}, "bury 1 2\r\n");
    check_wire({"BURIED", {1}, {}}, "BURIED 1\r\n");
    for (const auto* status :
         {"DELETED", "RELEASED", "BURIED", "NOT_FOUND", "TIMED_OUT", "DEADLINE_SOON", "DRAINING", "BAD_FORMAT",
          "UNKNOWN_COMMAND", "EXPECTED_CRLF", "JOB_TOO_BIG", "OUT_OF_MEMORY", "INTERNAL_ERROR"}) {
        check_wire({status, {}, {}}, std::string(status) + "\r\n");
    }
}

TEST(Beanstalk, FailsAtTheBrokenField) {
    for (auto bad : {"put 0 0 1 -1\r\n", "put 4294967296 0 1 0\r\n", "delete 1 \r\n", "reserve\n", "reserve\rX",
                     "bury 1\r\n", "RESERVED 1 3\r\nabc!"}) {
        EXPECT_FALSE(decode(bad)) << bad;
    }
    EXPECT_EQ(decode("put 0 0 1 65536\r\n").error(), "JOB_TOO_BIG");
    EXPECT_EQ(decode("other\r\n").error(), "UNKNOWN_COMMAND");
    EXPECT_FALSE(decode(std::string(223, 'x')));
    EXPECT_FALSE(encode({"put", {1, 2, 3, 4}, {}}));
    EXPECT_FALSE(encode({"reserve", {}, std::string{}}));
    EXPECT_FALSE(encode({"bury", {1, 4294967296ULL}, {}}));
    EXPECT_FALSE(encode({"put", {1, 0, 1}, std::string(65536, 'x')}));
}

TEST(Beanstalk, MaximumJobIncludesAllByteValues) {
    std::string body;
    for (unsigned i = 0; i < 65535; ++i) {
        body += static_cast<char>(i % 256);
    }
    Message job{"RESERVED", {1}, body};
    auto encoded = encode(job);
    ASSERT_TRUE(encoded);
    auto received = decode(*encoded);
    ASSERT_TRUE(received && *received);
    EXPECT_EQ(received->value().message, job);
    EXPECT_EQ(received->value().consumed, encoded->size());
    EXPECT_EQ(decode("unsupported verb\r\n").error(), "UNKNOWN_COMMAND");
}
}  // namespace
