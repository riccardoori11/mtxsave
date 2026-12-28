#pragma once

#include <algorithm>
#include <cstdint>
#include <optional>
#include <string>

namespace work {
// The text after "key": in a line of JSON, if it is a string. Quotes inside of
// strings are escaped, so this doesn't find a key in the text of another one.
inline std::optional<std::string> json_string(const std::string& line, const std::string& key) {
    auto at = line.find('"' + key + "\":");
    if (at == std::string::npos) return std::nullopt;
    at = line.find_first_not_of(' ', at + key.size() + 3);
    if (at == std::string::npos || line[at] != '"') return std::nullopt;
    std::string result;
    const auto unit = [&](std::size_t start) -> std::uint32_t {
        const auto digits = line.substr(std::min(start, line.size()), 4);
        if (digits.size() != 4 || digits.find_first_not_of("0123456789abcdefABCDEF") != std::string::npos) return 0xfffd;
        return static_cast<std::uint32_t>(std::stoul(digits, nullptr, 16));
    };
    for (++at; at < line.size(); ++at) {
        if (line[at] == '"') return result;
        if (line[at] != '\\') { result += line[at]; continue; }
        if (++at >= line.size()) break;
        const auto simple = std::string("nrtbf").find(line[at]);
        if (line[at] != 'u') { result += simple == std::string::npos ? line[at] : "\n\r\t\b\f"[simple]; continue; }
        auto code = unit(at + 1);
        at += 4;
        if (code >= 0xd800 && code < 0xdc00 && line.compare(std::min(at + 1, line.size()), 2, "\\u") == 0) {
            code = 0x10000 + ((code - 0xd800) << 10) + ((unit(at + 3) - 0xdc00) & 0x3ff);
            at += 6;
        }
        const auto add = [&](std::uint32_t byte) { result += static_cast<char>(byte); };
        if (code < 0x80) add(code);
        else if (code < 0x800) { add(0xc0 | code >> 6); add(0x80 | (code & 0x3f)); }
        else if (code < 0x10000) { add(0xe0 | code >> 12); add(0x80 | (code >> 6 & 0x3f)); add(0x80 | (code & 0x3f)); }
        else { add(0xf0 | code >> 18); add(0x80 | (code >> 12 & 0x3f)); add(0x80 | (code >> 6 & 0x3f)); add(0x80 | (code & 0x3f)); }
    }
    return std::nullopt;
}
// The same for a whole number.
inline std::optional<std::int64_t> json_number(const std::string& line, const std::string& key) {
    auto at = line.find('"' + key + "\":");
    if (at == std::string::npos) return std::nullopt;
    at = line.find_first_not_of(' ', at + key.size() + 3);
    const auto digits = at == std::string::npos ? "" : line.substr(at, line.find_first_not_of("0123456789", at) - at);
    if (digits.empty() || digits.size() > 18) return std::nullopt;
    return std::stoll(digits);
}
}
