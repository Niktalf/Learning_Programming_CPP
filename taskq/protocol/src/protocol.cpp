#include "taskq/protocol.hpp"

#include <algorithm>
#include <charconv>
#include <limits>
#include <utility>

namespace taskq::protocol {
namespace {
// В форме I обозначает номер задачи (64 бита), N — параметр (32 бита).
// Длина тела идёт в заголовке последней и вычисляется при кодировании.
struct Form {
    std::string_view verb;
    std::string_view fields;
    bool body = false;
};
constexpr Form forms[] = {{"put", "NNN", true},  {"reserve", ""},         {"reserve-with-timeout", "N"},
                          {"delete", "I"},       {"release", "INN"},      {"bury", "IN"},
                          {"INSERTED", "I"},     {"RESERVED", "I", true}, {"DELETED", ""},
                          {"RELEASED", ""},      {"BURIED", "I"},         {"BURIED", ""},
                          {"NOT_FOUND", ""},     {"TIMED_OUT", ""},       {"DEADLINE_SOON", ""},
                          {"DRAINING", ""},      {"BAD_FORMAT", ""},      {"UNKNOWN_COMMAND", ""},
                          {"EXPECTED_CRLF", ""}, {"JOB_TOO_BIG", ""},     {"OUT_OF_MEMORY", ""},
                          {"INTERNAL_ERROR", ""}};
constexpr std::size_t max_header = 224;
constexpr std::size_t max_body = 65535;

std::expected<const Form*, std::string> lookup(std::string_view verb, std::size_t count) {
    bool known = false;
    for (const auto& form : forms) {
        if (form.verb != verb) {
            continue;
        }
        known = true;
        if (count == form.fields.size() + form.body) {
            return &form;
        }
    }
    return std::unexpected(known ? "BAD_FORMAT" : "UNKNOWN_COMMAND");
}

bool fields_fit(const Form& form, const std::vector<std::uint64_t>& values) {
    for (std::size_t i = 0; i < form.fields.size(); ++i) {
        if (form.fields[i] == 'N' && values[i] > std::numeric_limits<std::uint32_t>::max()) {
            return false;
        }
    }
    return true;
}
}  // namespace

Decoded decode(std::string_view bytes) {
    auto prefix = bytes.substr(0, max_header);
    auto end = prefix.find_first_of("\r\n");
    if (end == prefix.npos || end > max_header - 2) {
        if (bytes.size() > max_header - 2) {
            return std::unexpected("BAD_FORMAT");
        }
        return std::nullopt;
    }
    if (prefix[end] != '\r') {
        return std::unexpected("BAD_FORMAT");
    }
    if (prefix.size() == end + 1) {
        return std::nullopt;
    }
    if (prefix[end + 1] != '\n') {
        return std::unexpected("BAD_FORMAT");
    }
    auto line = prefix.substr(0, end);
    auto space = line.find(' ');
    Message message{std::string(line.substr(0, space)), {}, std::nullopt};
    if (message.verb.empty()) {
        return std::unexpected("BAD_FORMAT");
    }
    if (!std::ranges::any_of(forms, [&](const Form& form) { return form.verb == message.verb; })) {
        return std::unexpected("UNKNOWN_COMMAND");
    }
    while (space != line.npos) {
        line.remove_prefix(space + 1);
        space = line.find(' ');
        auto field = line.substr(0, space);
        std::uint64_t value{};
        auto [ptr, ec] = std::from_chars(field.data(), field.data() + field.size(), value);
        if (field.empty() || ptr != field.data() + field.size() || ec != std::errc{}) {
            return std::unexpected("BAD_FORMAT");
        }
        message.numbers.push_back(value);
    }
    auto form = lookup(message.verb, message.numbers.size());
    if (!form) {
        return std::unexpected(form.error());
    }
    if (!fields_fit(**form, message.numbers)) {
        return std::unexpected("BAD_FORMAT");
    }
    std::size_t used = end + 2;
    if ((*form)->body) {
        auto length = message.numbers.back();
        message.numbers.pop_back();
        if (length > max_body) {
            return std::unexpected("JOB_TOO_BIG");
        }
        auto tail = bytes.substr(used);
        // CRLF внутри тела принадлежит задаче. Проверяем только два байта
        // за объявленной границей, даже если следующая команда уже в буфере.
        if (tail.size() <= length) {
            return std::nullopt;
        }
        if (tail[length] != '\r') {
            return std::unexpected("EXPECTED_CRLF");
        }
        if (tail.size() == length + 1) {
            return std::nullopt;
        }
        if (tail[length + 1] != '\n') {
            return std::unexpected("EXPECTED_CRLF");
        }
        message.body = std::string(tail.substr(0, length));
        used += length + 2;
    }
    return Frame{std::move(message), used};
}

std::expected<std::string, std::string> encode(const Message& message) {
    auto form = lookup(message.verb, message.numbers.size() + message.body.has_value());
    if (!form) {
        return std::unexpected(form.error());
    }
    if ((*form)->body != message.body.has_value() || !fields_fit(**form, message.numbers)) {
        return std::unexpected("BAD_FORMAT");
    }
    std::string line = message.verb;
    for (auto value : message.numbers) {
        line += " " + std::to_string(value);
    }
    if (message.body) {
        if (message.body->size() > max_body) {
            return std::unexpected("JOB_TOO_BIG");
        }
        line += " " + std::to_string(message.body->size());
    }
    line += "\r\n";
    if (message.body) {
        line += *message.body + "\r\n";
    }
    return line;
}
}  // namespace taskq::protocol
