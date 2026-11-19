#include "kvs/runtime.hpp"

#include <charconv>
#include <cstddef>
#include <format>
#include <optional>
#include <string>
#include <string_view>

namespace kvs {

std::string Metrics::to_string() const {
    // Четыре загрузки — четыре независимых значения: снимок не согласован
    // (см. комментарий к Metrics), каждое число верно само по себе.
    return std::format("ops={} hits={} misses={} expired={}", ops.load(std::memory_order_relaxed),
                       hits.load(std::memory_order_relaxed), misses.load(std::memory_order_relaxed),
                       expired.load(std::memory_order_relaxed));
}

std::string RuntimeConfig::to_string() const {
    return std::format("max-value={} keys-limit={} sweep-ms={}", max_value, keys_limit, sweep_period.count());
}

namespace {

[[nodiscard]] std::optional<std::size_t> number(std::string_view text) noexcept {
    std::size_t value = 0;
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
    if (name == "max-value") {
        config.max_value = *parsed;
    } else if (name == "keys-limit") {
        if (*parsed == 0) {
            return std::string("keys-limit must be positive");
        }
        config.keys_limit = *parsed;
    } else if (name == "sweep-ms") {
        if (*parsed == 0) {
            return std::string("sweep-ms must be positive");
        }
        config.sweep_period = std::chrono::milliseconds(*parsed);
    } else {
        return std::format("unknown setting: {} (max-value, keys-limit, sweep-ms)", name);
    }
    return std::nullopt;
}

}  // namespace kvs
