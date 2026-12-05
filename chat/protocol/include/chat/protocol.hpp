#pragma once

#include <cstddef>
#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace chat::protocol {

struct Message {
    std::string source;
    std::string command;
    std::vector<std::string> params;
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

}  // namespace chat::protocol
