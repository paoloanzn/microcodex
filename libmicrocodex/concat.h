// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <expected>  // IWYU pragma: keep (used by the TRY macros)
#include <initializer_list>
#include <string>
#include <string_view>
#include <utility>  // IWYU pragma: keep (used by the TRY macros)

// Evaluates an std::expected. An error is returned from the enclosing function;
// otherwise `name` refers to the value:
//
//     TRY(text, readFile(path));
//     return parse(text);
//
// These are macros because only a macro can return from its caller.
// NOLINTBEGIN(cppcoreguidelines-macro-usage)
#define TRY(name, ...)                                                            \
    auto name##_result = (__VA_ARGS__);                                           \
    if (!name##_result) return std::unexpected(std::move(name##_result).error()); \
    auto& name = *name##_result

// The same for an std::expected whose value is not needed.
#define TRY_VOID(...) \
    if (auto checked = (__VA_ARGS__); !checked) return std::unexpected(std::move(checked).error())
// NOLINTEND(cppcoreguidelines-macro-usage)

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
inline constexpr std::string_view hex_digits = "0123456789abcdef";
// The value of a hexadecimal digit, or -1.
constexpr int hexDigit(const char character) {
    const char c = lowercase(character);
    if (c >= '0' && c <= '9') return c - '0';
    return c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
}

struct Base64Format {
    std::string_view alphabet;
    bool padded;
};
inline constexpr Base64Format base64{.alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/",
                                     .padded = true};
inline constexpr Base64Format base64_url{.alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_",
                                         .padded = false};

inline std::string base64Encode(const std::string_view bytes, const Base64Format& format) {
    std::string encoded;
    encoded.reserve((bytes.size() + 2) / 3 * 4);
    for (std::size_t index = 0; index < bytes.size(); index += 3) {
        const std::string_view chunk = bytes.substr(index, 3);
        std::uint32_t group = 0;
        for (std::size_t byte = 0; byte < 3; ++byte) {
            group <<= 8U;
            if (byte < chunk.size()) group |= static_cast<unsigned char>(chunk[byte]);
        }
        // n bytes take n + 1 digits.
        for (std::size_t digit = 0; digit < 4; ++digit) {
            if (digit <= chunk.size()) {
                encoded += format.alphabet[(group >> (18 - (6 * digit))) & 63U];
            } else if (format.padded) {
                encoded += '=';
            }
        }
    }
    return encoded;
}

// Where the UTF-8 character that ends at `offset` starts.
constexpr std::size_t previousUtf8(const std::string_view text, std::size_t offset) {
    if (offset == 0) {
        return 0;
    }
    --offset;
    while (offset > 0 && (static_cast<unsigned char>(text[offset]) & 0xc0) == 0x80) {
        --offset;
    }
    return offset;
}

constexpr bool equalsIgnoringCase(const std::string_view left, const std::string_view right) {
    return std::ranges::equal(left, right, {}, lowercase, lowercase);
}

}  // namespace microcodex
