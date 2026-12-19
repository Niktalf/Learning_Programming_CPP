#include "chat/protocol.hpp"

#include <algorithm>
#include <utility>

namespace chat::protocol {
namespace {
constexpr std::size_t max_line = 512;

bool valid_command(std::string_view word) {
    const auto letter = [](char c) { return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z'); };
    const auto digit = [](char c) { return c >= '0' && c <= '9'; };
    return (!word.empty() && std::ranges::all_of(word, letter)) ||
           (word.size() == 3 && std::ranges::all_of(word, digit));
}

bool forbidden(std::string_view text) {
    return text.find_first_of(std::string_view("\0\r\n", 3)) != text.npos;
}

std::string_view next_word(std::string_view& line) {
    auto space = line.find(' ');
    auto word = line.substr(0, space);
    line.remove_prefix(word.size());
    while (line.starts_with(' ')) {
        line.remove_prefix(1);
    }
    return word;
}
}  // namespace

Decoded decode(std::string_view bytes) {
    auto prefix = bytes.substr(0, max_line);
    auto end = prefix.find_first_of(std::string_view("\0\r\n", 3));
    if (end == prefix.npos || end > max_line - 2) {
        if (bytes.size() > max_line - 2) {
            return std::unexpected("line too long");
        }
        return std::nullopt;
    }
    if (prefix[end] != '\r') {
        return std::unexpected("invalid line delimiter");
    }
    if (prefix.size() == end + 1) {
        return std::nullopt;
    }
    if (prefix[end + 1] != '\n') {
        return std::unexpected("expected LF");
    }

    auto line = prefix.substr(0, end);
    Message message;
    if (line.starts_with(':')) {
        line.remove_prefix(1);
        message.source = next_word(line);
        if (message.source.empty()) {
            return std::unexpected("empty source");
        }
    }
    message.command = next_word(line);
    if (!valid_command(message.command)) {
        return std::unexpected("invalid command");
    }
    while (!line.empty()) {
        if (message.params.size() == 15) {
            return std::unexpected("too many parameters");
        }
        if (line.starts_with(':')) {
            message.params.emplace_back(line.substr(1));
            break;
        }
        message.params.emplace_back(next_word(line));
    }
    return Frame{std::move(message), end + 2};
}

std::expected<std::string, std::string> encode(const Message& message) {
    if (!valid_command(message.command)) {
        return std::unexpected("invalid command");
    }
    if (message.params.size() > 15) {
        return std::unexpected("too many parameters");
    }
    std::string line;
    if (!message.source.empty()) {
        if (forbidden(message.source) || message.source.contains(' ')) {
            return std::unexpected("invalid source");
        }
        line = ":" + message.source + " ";
    }
    line += message.command;
    for (std::size_t i = 0; i < message.params.size(); ++i) {
        const auto& param = message.params[i];
        if (forbidden(param)) {
            return std::unexpected("invalid parameter");
        }
        bool trailing = param.empty() || param.starts_with(':') || param.contains(' ');
        bool last = i + 1 == message.params.size();
        if (trailing && !last) {
            return std::unexpected("invalid middle parameter");
        }
        line += ' ';
        // Двоеточие перед простым последним словом необязательно. На
        // пределе длины сохраняем возможность передать его без маркера.
        bool text_command = message.command == "PRIVMSG" || message.command == "NOTICE";
        if (trailing || (last && text_command && line.size() + param.size() + 3 <= max_line)) {
            line += ':';
        }
        line += param;
    }
    if (line.size() > max_line - 2) {
        return std::unexpected("line too long");
    }
    return line + "\r\n";
}
}  // namespace chat::protocol
