// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <algorithm>
#include <cstddef>
#include <expected>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "libmicrocodex/turns/context_compaction.h"

namespace microcodex {

struct ModelContextLimits {
    std::string name;
    std::size_t context_window_tokens;
    std::size_t maximum_context_window_tokens;
    std::size_t effective_context_window_percent;
    // The model's own compaction threshold, or the largest number without one.
    std::size_t compact_at_tokens;

    // The window to use when the user asked for `requested` tokens: never more
    // than the model's maximum, and its default for zero.
    [[nodiscard]] std::size_t window(const std::size_t requested) const {
        return requested == 0 ? context_window_tokens : std::min(requested, maximum_context_window_tokens);
    }
};

std::expected<std::vector<ModelContextLimits>, std::string> parseModelContextLimits(std::string_view response);
std::expected<std::vector<ModelContextLimits>, std::string> fetchModelContextLimits(std::string_view responses_endpoint,
                                                                                    std::string_view access_token,
                                                                                    std::string_view account_id);
const ModelContextLimits* findModelContextLimits(std::span<const ModelContextLimits> models,
                                                 std::string_view name) noexcept;
// Sets the limits that follow from a context window of ModelContextLimits::window(requested) tokens.
void applyContextWindow(CompactionConfig& config, const ModelContextLimits& model, std::size_t requested);

}  // namespace microcodex
