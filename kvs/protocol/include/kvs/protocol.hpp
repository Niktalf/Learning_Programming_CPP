#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace kvs::protocol {

struct Status {
    std::string text;
    bool operator==(const Status&) const = default;
};
struct ErrorReply {
    std::string text;
    bool operator==(const ErrorReply&) const = default;
};
struct Bulk {
    std::optional<std::string> bytes;
    bool operator==(const Bulk&) const = default;
};

struct Message {
    using Array = std::vector<Message>;
    std::variant<Status, ErrorReply, std::int64_t, Bulk, std::optional<Array>> value;
    bool operator==(const Message&) const = default;
};

struct Frame {
    Message message;
    std::size_t consumed;
};

// Одна попытка разбора с начала буфера. При nullopt вызывающий сохраняет
// весь префикс, дописывает новые байты и повторяет вызов.
using Decoded = std::expected<std::optional<Frame>, std::string>;
[[nodiscard]] Decoded decode(std::string_view bytes);
[[nodiscard]] std::expected<std::string, std::string> encode(const Message& message);

}  // namespace kvs::protocol
