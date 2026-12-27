// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

#include "libmicrocodex/join_and_trim.h"

namespace microcodex {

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

// The current time as "2026-01-31T23:59:59Z".
inline std::string utcTimestamp() {
    const auto now = std::chrono::floor<std::chrono::seconds>(std::chrono::system_clock::now());
    const auto today = std::chrono::floor<std::chrono::days>(now);
    const std::chrono::year_month_day date(today);
    const std::chrono::hh_mm_ss time(now - today);
    std::string text = "0000-00-00T00:00:00Z";
    // Writes a number so that its last digit is at `end`.
    const auto put = [&text](std::size_t end, unsigned value) {
        for (; value != 0; value /= 10) text[end--] = static_cast<char>('0' + (value % 10));
    };
    put(3, static_cast<unsigned>(static_cast<int>(date.year())));
    put(6, static_cast<unsigned>(date.month()));
    put(9, static_cast<unsigned>(date.day()));
    put(12, static_cast<unsigned>(time.hours().count()));
    put(15, static_cast<unsigned>(time.minutes().count()));
    put(18, static_cast<unsigned>(time.seconds().count()));
    return text;
}

}  // namespace microcodex
