// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#pragma once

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

}  // namespace microcodex
