#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace taskq::protocol {

struct Message {
    std::string verb;
    // Длину вычисляет кодек из тела. nullopt и тело длиной ноль различаются.
    std::vector<std::uint64_t> numbers;
    std::optional<std::string> body;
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

}  // namespace taskq::protocol
