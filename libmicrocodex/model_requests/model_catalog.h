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

namespace microcodex {

// The user-facing reasoning effort values, in the order they are listed.
std::span<const std::string_view> reasoningEffortValues() noexcept;
// The same values, separated by ", ".
std::string reasoningEffortList();

// Checks a user-facing effort value. `source` names where the value came from
// ("--effort", "MICROCODEX_EFFORT" or "/effort") in the error message.
std::expected<void, std::string> validateReasoningEffort(std::string_view effort, std::string_view source);

// `percent` percent of `value`, without overflow.
constexpr std::size_t percentage(const std::size_t value, const std::size_t percent) {
    return (value / 100 * percent) + (value % 100 * percent / 100);
}

// What the API calls fast mode, in the catalog and in a request.
inline constexpr std::string_view fast_service_tier = "priority";

struct ModelContextLimits {
    // Where compaction starts without a lower threshold of the model's own.
    static constexpr std::size_t usual_compact_at_percent = 90;

    std::string name;
    std::size_t context_window_tokens;
    std::size_t maximum_context_window_tokens;
    std::size_t effective_context_window_percent;
    // The model's own compaction threshold, or the largest number without one.
    std::size_t compact_at_tokens;
    // Whether the model has a fast mode, and uses it unless the user says otherwise.
    bool has_fast_mode = false;
    bool fast_by_default = false;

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

}  // namespace microcodex
