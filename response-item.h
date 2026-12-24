// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <expected>
#include <optional>
#include <span>
#include <string>
#include <string_view>

#include "model-catalog.h"

namespace microcodex {

namespace anthropic {
inline constexpr std::string_view protocol_version = "2.1.332";
// Subscription requests use Claude's spelling for known built-in tools.
std::string_view toolName(std::string_view name, bool outgoing);
std::expected<void, std::string> appendMessages(std::string& body, std::string_view leading,
                                                std::span<const std::string> items, std::string_view final_item);
}  // namespace anthropic

struct ToolCall {
    std::string call_id;
    std::string name;
    // The Responses API sends function arguments as JSON encoded in a string.
    std::string arguments;
};

struct ToolOutput {
    std::string call_id;
    std::string output;
    bool failed = false;
};

struct ResponseMessage {
    std::string role;
    std::string text;
};

std::string userMessageItem(std::string_view message);
std::string assistantMessageItem(std::string_view message);
// The message that stands for compacted turns.
std::string summaryItem(std::string_view summary);
// The message that ends an interrupted turn.
std::string turnAbortedItem(std::string_view reason);
std::string toolOutputItem(const ToolOutput& output, Provider provider);

std::expected<std::string, std::string> responseItemType(std::string_view item);
std::expected<std::optional<ResponseMessage>, std::string> responseMessage(std::string_view item);
std::expected<std::optional<ToolCall>, std::string> responseToolCall(std::string_view item);
std::expected<std::optional<ToolOutput>, std::string> responseToolOutput(std::string_view item);

}  // namespace microcodex
