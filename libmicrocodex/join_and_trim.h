// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <algorithm>
#include <cstddef>
#include <initializer_list>
#include <string>
#include <string_view>

namespace microcodex {

// One shared implementation for any mix of literals, strings and views.
// The result owns its bytes before temporary arguments go out of scope.
inline std::string concat(const std::initializer_list<std::string_view> parts) {
    std::string result;
    std::size_t size = 0;
    for (const std::string_view part : parts) size += part.size();
    result.reserve(size);
    for (const std::string_view part : parts) result.append(part);
    return result;
}

// What std::isspace accepts in the C locale.
inline constexpr std::string_view all_whitespace = " \t\n\v\f\r";
constexpr bool isSpace(const char c) { return all_whitespace.contains(c); }

// The text without the characters of `whitespace` at its start, at its end, or
// at both. What counts as whitespace differs between the formats we read.
constexpr std::string_view trimStart(const std::string_view text, const std::string_view whitespace) {
    return text.substr(std::min(text.find_first_not_of(whitespace), text.size()));
}
constexpr std::string_view trimEnd(const std::string_view text, const std::string_view whitespace) {
    return text.substr(0, text.find_last_not_of(whitespace) + 1);
}
constexpr std::string_view trim(const std::string_view text, const std::string_view whitespace = all_whitespace) {
    return trimEnd(trimStart(text, whitespace), whitespace);
}
// One line without its line end and the blanks around its text.
constexpr std::string_view trimLine(const std::string_view line) { return trimStart(trimEnd(line, " \t\r\n"), " \t"); }

// ASCII only, so the result does not depend on a locale.
constexpr char lowercase(const char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; }
constexpr bool equalsIgnoringCase(const std::string_view left, const std::string_view right) {
    return std::ranges::equal(left, right, {}, lowercase, lowercase);
}

}  // namespace microcodex
