// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <algorithm>
#include <concepts>
#include <cstddef>
#include <initializer_list>
#include <string>
#include <string_view>

namespace microcodex {

// A literal, string or view for concat(). Measuring the literals while compiling,
// instead of at each call, makes the executable 2 KiB smaller.
class Piece {
public:
    // NOLINTBEGIN(google-explicit-constructor): concat() takes any mix of these.
    template <std::size_t Size>
    // NOLINTNEXTLINE(*-avoid-c-arrays,*-array-to-pointer-decay): the type of a literal.
    consteval Piece(const char (&literal)[Size]) : text_(literal) {}
    template <std::convertible_to<std::string_view> Text>
    constexpr Piece(const Text& text) : text_(text) {}
    constexpr Piece(const char* text, std::size_t size) : text_(text, size) {}
    // NOLINTEND(google-explicit-constructor)

    [[nodiscard]] constexpr std::string_view text() const { return text_; }

private:
    std::string_view text_;
};

// One shared implementation for any mix of literals, strings and views.
// The result owns its bytes before temporary arguments go out of scope.
inline std::string concat(const std::initializer_list<Piece> parts) {
    std::string result;
    std::size_t size = 0;
    for (const Piece& part : parts) size += part.text().size();
    result.reserve(size);
    for (const Piece& part : parts) result.append(part.text());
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
