#include "kvs/protocol.hpp"

#include <charconv>
#include <type_traits>
#include <utility>

namespace kvs::protocol {
namespace {
constexpr std::size_t max_line = 4096;
constexpr std::size_t max_bulk = 1 << 20;
constexpr std::size_t max_items = 4096;
constexpr std::size_t max_depth = 32;
constexpr std::size_t max_frame = 4 << 20;

bool decimal(std::string_view text, std::int64_t& value, bool allow_plus) {
    if (text.empty()) {
        return false;
    }
    if (allow_plus && text.front() == '+') {
        text.remove_prefix(1);
        if (text.empty() || text.front() == '-') {
            return false;
        }
    }
    auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), value);
    return ec == std::errc{} && end == text.data() + text.size();
}

Decoded parse(std::string_view bytes, std::size_t depth) {
    if (bytes.empty()) {
        return std::nullopt;
    }
    const char tag = bytes.front();
    if (std::string_view("+-:$*").find(tag) == std::string_view::npos) {
        return std::unexpected("unknown RESP type");
    }

    auto line = bytes.substr(1, max_line + 1);
    auto end = line.find_first_of("\r\n");
    if (end == line.npos) {
        if (line.size() > max_line) {
            return std::unexpected("header too long");
        }
        return std::nullopt;
    }
    if (line[end] != '\r') {
        return std::unexpected("expected CRLF");
    }
    if (end + 2 == bytes.size()) {
        return std::nullopt;
    }
    if (bytes[end + 2] != '\n') {
        return std::unexpected("expected CRLF");
    }
    line = line.substr(0, end);
    std::size_t used = end + 3;
    if (tag == '+') {
        return Frame{Message{Status{std::string(line)}}, used};
    }
    if (tag == '-') {
        return Frame{Message{ErrorReply{std::string(line)}}, used};
    }

    std::int64_t n{};
    if (!decimal(line, n, tag == ':')) {
        return std::unexpected("invalid number");
    }
    if (tag == ':') {
        return Frame{Message{n}, used};
    }
    if (line.starts_with('-') && line != "-1") {
        return std::unexpected("invalid length");
    }
    if (tag == '$') {
        if (n == -1) {
            return Frame{Message{Bulk{}}, used};
        }
        if (n > static_cast<std::int64_t>(max_bulk)) {
            return std::unexpected("bulk too large");
        }
        auto length = static_cast<std::size_t>(n);
        const auto tail = bytes.substr(used);
        if (tail.size() <= length) {
            return std::nullopt;
        }
        if (tail[length] != '\r') {
            return std::unexpected("expected bulk CRLF");
        }
        if (tail.size() == length + 1) {
            return std::nullopt;
        }
        if (tail[length + 1] != '\n') {
            return std::unexpected("expected bulk CRLF");
        }
        return Frame{Message{Bulk{std::string(tail.substr(0, length))}}, used + length + 2};
    }

    if (depth >= max_depth) {
        return std::unexpected("array too deep");
    }
    if (n == -1) {
        return Frame{Message{std::optional<Message::Array>{}}, used};
    }
    if (n > static_cast<std::int64_t>(max_items)) {
        return std::unexpected("too many items");
    }
    Message::Array items;
    for (std::int64_t i = 0; i < n; ++i) {
        auto child = parse(bytes.substr(used), depth + 1);
        if (!child || !*child) {
            return child;
        }
        used += (**child).consumed;
        items.push_back(std::move((**child).message));
    }
    return Frame{Message{std::optional{std::move(items)}}, used};
}

using Written = std::expected<void, std::string>;
Written append(const Message& message, std::string& out, std::size_t depth) {
    return std::visit(
        [&](const auto& item) -> Written {
            using T = std::decay_t<decltype(item)>;
            if constexpr (std::is_same_v<T, Status> || std::is_same_v<T, ErrorReply>) {
                if (item.text.size() > max_line || item.text.find_first_of("\r\n") != item.text.npos) {
                    return std::unexpected("invalid simple line");
                }
                out += std::is_same_v<T, Status> ? '+' : '-';
                out += item.text + "\r\n";
            } else if constexpr (std::is_same_v<T, std::int64_t>) {
                out += ":" + std::to_string(item) + "\r\n";
            } else if constexpr (std::is_same_v<T, Bulk>) {
                if (!item.bytes) {
                    out += "$-1\r\n";
                } else {
                    if (item.bytes->size() > max_bulk) {
                        return std::unexpected("bulk too large");
                    }
                    out += "$" + std::to_string(item.bytes->size()) + "\r\n";
                    out += *item.bytes;
                    out += "\r\n";
                }
            } else {
                if (depth >= max_depth) {
                    return std::unexpected("array too deep");
                }
                if (!item) {
                    out += "*-1\r\n";
                } else {
                    if (item->size() > max_items) {
                        return std::unexpected("too many items");
                    }
                    out += "*" + std::to_string(item->size()) + "\r\n";
                    for (const auto& child : *item) {
                        if (auto result = append(child, out, depth + 1); !result) {
                            return result;
                        }
                    }
                }
            }
            if (out.size() > max_frame) {
                return std::unexpected("frame too large");
            }
            return {};
        },
        message.value);
}
}  // namespace

Decoded decode(std::string_view bytes) {
    auto result = parse(bytes.substr(0, max_frame), 0);
    if (result && !*result && bytes.size() >= max_frame) {
        return std::unexpected("frame too large");
    }
    return result;
}

std::expected<std::string, std::string> encode(const Message& message) {
    std::string out;
    if (auto result = append(message, out, 0); !result) {
        return std::unexpected(result.error());
    }
    return out;
}
}  // namespace kvs::protocol
