#include "chat/runtime.hpp"

#include <charconv>
#include <cstddef>
#include <cstdint>
#include <format>
#include <optional>
#include <string>
#include <string_view>

namespace chat {

std::string Metrics::to_string() const {
    // Четыре независимых загрузки: снимок не согласован (комментарий к Metrics).
    return std::format("delivered={} connections={} rooms={} timed-out={}", delivered.load(std::memory_order_relaxed),
                       connections.load(std::memory_order_relaxed), rooms.load(std::memory_order_relaxed),
                       timed_out.load(std::memory_order_relaxed));
}

std::string RuntimeConfig::to_string() const {
    return std::format("max-message={} idle-timeout={} max-rooms={}", max_message, idle_timeout.count(), max_rooms);
}

namespace {

[[nodiscard]] std::optional<std::uint64_t> number(std::string_view text) noexcept {
    std::uint64_t value = 0;
    const char* const last = text.data() + text.size();
    const auto [end, error] = std::from_chars(text.data(), last, value);
    if (text.empty() || error != std::errc{} || end != last) {
        return std::nullopt;
    }
    return value;
}

}  // namespace

std::optional<std::string> set_field(RuntimeConfig& config, std::string_view name, std::string_view value) {
    const auto parsed = number(value);
    if (!parsed) {
        return std::format("{} must be a non-negative integer: {}", name, value);
    }
    if (name == "max-message") {
        config.max_message = static_cast<std::size_t>(*parsed);
    } else if (name == "idle-timeout") {
        if (*parsed > 86400) {
            return std::string("idle-timeout must be 0..86400 seconds");
        }
        config.idle_timeout = std::chrono::seconds(*parsed);
    } else if (name == "max-rooms") {
        config.max_rooms = static_cast<std::size_t>(*parsed);
    } else {
        return std::format("unknown setting: {} (max-message, idle-timeout, max-rooms)", name);
    }
    return std::nullopt;
}

}  // namespace chat
