// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <expected>  // IWYU pragma: keep (used by the macros)
#include <utility>   // IWYU pragma: keep (used by the macros)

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
