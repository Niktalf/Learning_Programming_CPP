#include "taskq/runtime.hpp"

#include <charconv>
#include <cstddef>
#include <cstdint>
#include <format>
#include <optional>
#include <string>
#include <string_view>

namespace taskq {

std::string Metrics::to_string() const {
    // Пять независимых загрузок: снимок не согласован (комментарий к Metrics).
    return std::format("submitted={} completed={} failed={} expired={} workers={}",
                       submitted.load(std::memory_order_relaxed), completed.load(std::memory_order_relaxed),
                       failed.load(std::memory_order_relaxed), expired.load(std::memory_order_relaxed),
                       workers.load(std::memory_order_relaxed));
}

std::string RuntimeConfig::to_string() const {
    return std::format("lease-timeout={} max-body={} attempts={}", lease_timeout.count(), max_body,
                       retry.attempts());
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
    if (name == "lease-timeout") {
        if (*parsed == 0 || *parsed > 86400) {
            return std::string("lease-timeout must be 1..86400 seconds");
        }
        config.lease_timeout = std::chrono::seconds(*parsed);
    } else if (name == "max-body") {
        config.max_body = static_cast<std::size_t>(*parsed);
    } else if (name == "attempts") {
        if (*parsed == 0 || *parsed > 100) {
            return std::string("attempts must be 1..100");
        }
        config.retry = RetryPolicy(static_cast<std::uint32_t>(*parsed), config.retry.backoff());
    } else {
        return std::format("unknown setting: {} (lease-timeout, max-body, attempts)", name);
    }
    return std::nullopt;
}

}  // namespace taskq
