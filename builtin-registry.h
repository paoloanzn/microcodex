// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <array>
#include <cstddef>

namespace microcodex::builtin {

constexpr bool isCommandNameCharacter(const char character) {
    return (character >= 'a' && character <= 'z') || (character >= '0' && character <= '9') || character == '-';
}

// Validate the full registry, including entries not enabled in this session.
// Dynamically supplied extensions still need their own runtime checks.
template <typename Entry, std::size_t Count>
consteval bool distinctNames(const std::array<Entry, Count>& entries) {
    for (std::size_t index = 0; index < Count; ++index) {
        const auto name = entries.at(index).name;
        if (name.empty()) return false;
        for (std::size_t prior = 0; prior < index; ++prior) {
            if (name == entries.at(prior).name) return false;
        }
    }
    return true;
}

}  // namespace microcodex::builtin
