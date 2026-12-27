// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#include "libmicrocodex/turns/context_compaction.h"

#include <algorithm>
#include <cstddef>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "libmicrocodex/conversations/history_items.h"
#include "libmicrocodex/size_optimization.h"

MICROCODEX_SIZE_BEGIN

namespace microcodex {

namespace {

// Code and JSON tend to use more tokens per byte than prose. Three bytes per
// token is intentionally conservative and avoids a tokenizer.
constexpr std::size_t bytes_per_token = 3;

// Messages that MicroCodex wrote in the user's name do not count. The compacted
// context already accounts for them.
std::optional<ResponseMessage> userMessage(const std::string_view item) {
    auto message = responseMessage(item).value_or(std::nullopt);
    if (!message || message->role != "user") return std::nullopt;
    const std::string_view text = message->text;
    if (text.starts_with("<conversation_summary>\n") || text.starts_with("<turn_aborted>\n") ||
        text.starts_with("<background_command>\n")) {
        return std::nullopt;
    }
    return message;
}

}  // namespace

std::string summaryRequestItem() {
    return userMessageItem(
        "Summarize the conversation so far for another coding agent that must continue the work. "
        "Be concise and structured. Include the user's goal and constraints, key decisions, files changed, "
        "important findings, unresolved errors and the remaining work. Leave out AGENTS.md instructions, which "
        "that agent also gets. Reply with the summary only.");
}

std::vector<std::string> retainedMessages(const std::span<const std::string> items, const CompactionConfig& config) {
    std::size_t tokens = config.retained_context_tokens;
    // Leave room to work in, also with a small window or an early threshold.
    if (config.compact_at_tokens != 0) tokens = std::min(tokens, config.compact_at_tokens / 3);
    std::size_t budget = tokens * bytes_per_token;

    std::vector<std::string> kept;
    for (std::size_t index = items.size(); index > 0 && budget > 0; --index) {
        const std::string& item = items[index - 1];
        auto message = userMessage(item);
        if (!message) continue;
        if (item.size() <= budget) {
            kept.push_back(item);
            budget -= item.size();
        } else {
            message->text.resize(std::min(message->text.size(), budget));
            kept.push_back(userMessageItem(message->text + "\n[Message shortened]"));
            budget = 0;
        }
    }
    std::ranges::reverse(kept);
    return kept;
}

std::vector<std::string> withoutNewestOutputs(const std::span<const std::string> items, const std::size_t tokens) {
    std::vector<std::string> shortened(items.begin(), items.end());
    for (std::size_t index = items.size(); index > 0 && estimateContextTokens(shortened) > tokens; --index) {
        auto output = responseToolOutput(items[index - 1]).value_or(std::nullopt);
        if (!output) continue;
        output->output = "Output exceeded the available model context and was removed";
        shortened[index - 1] = toolOutputItem(*output);
    }
    return shortened;
}

std::size_t estimateContextTokens(const std::span<const std::string> items) {
    std::size_t bytes = 0;
    for (const std::string& item : items) bytes += item.size();
    return (bytes + bytes_per_token - 1) / bytes_per_token;
}

}  // namespace microcodex

MICROCODEX_SIZE_END
