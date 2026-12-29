// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <algorithm>
#include <cstddef>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "libmicrocodex/model_requests/model_catalog.h"

namespace microcodex {

// The policy of context compaction, without I/O: when it runs, what stays
// readable and what a request leaves out. CodexApi makes the requests and
// installs their result.
struct CompactionConfig {
    std::size_t context_limit_tokens;
    // Zero turns automatic compaction off.
    std::size_t compact_at_tokens;
    // Budget for the user messages kept word for word.
    std::size_t retained_context_tokens;

    [[nodiscard]] bool needed(const std::size_t tokens) const {
        return compact_at_tokens != 0 && tokens >= std::min(compact_at_tokens, context_limit_tokens);
    }
    // Compaction in the background starts at 75% of the context window, when
    // compact_at_tokens is its usual 90%. Codex starts at 65%.
    [[nodiscard]] bool backgroundDue(const std::size_t tokens) const {
        return compact_at_tokens != 0 && tokens >= compact_at_tokens / 6 * 5;
    }
};

// The last item of a request that asks the server to compact its input.
inline constexpr std::string_view compaction_trigger_item = R"({"type":"compaction_trigger"})";

// The last item of a request that asks the model for a summary instead.
std::string summaryRequestItem();

// The user's messages in `items` that stay next to a compacted context: the
// newest ones that fit in the budget. The oldest of them may be shortened.
std::vector<std::string> retainedMessages(std::span<const std::string> items, const CompactionConfig& config);

// Copies `items` without the newest tool outputs, as many as it takes to get
// down to `tokens`. A batch of large outputs can grow the context past what
// even a compaction request may send.
std::vector<std::string> withoutNewestOutputs(std::span<const std::string> items, std::size_t tokens);

std::size_t estimateContextTokens(std::span<const std::string> items);

// Sets the limits that follow from a context window of ModelContextLimits::window(requested) tokens.
void applyContextWindow(CompactionConfig& config, const ModelContextLimits& model, std::size_t requested);

}  // namespace microcodex
