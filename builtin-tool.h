// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <chrono>
#include <expected>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>

#include "tool.h"

namespace microcodex::builtin {

// A built-in owns its schema and adapter alongside the implementation. A
// function reference is mandatory and cannot capture session or UI state.
using Result = std::expected<ToolResult, std::string>;
struct Definition {
    std::string_view description;
    std::string_view parameters;
    Result (&execute)(const ToolArguments&, std::stop_token);
    bool parent_only = false;
    bool interactive_only = false;
    std::optional<std::chrono::seconds> timeout = std::nullopt;
};

extern const Definition read_tool;
extern const Definition write_tool;
extern const Definition edit_tool;
extern const Definition glob_tool;
extern const Definition bash_tool;
extern const Definition agent_tool;
extern const Definition ask_user_question_tool;

}  // namespace microcodex::builtin
