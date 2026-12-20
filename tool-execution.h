// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <chrono>
#include <cstddef>
#include <expected>
#include <memory>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

#include "event-emitter.h"
#include "response-item.h"
#include "tool.h"

namespace microcodex::detail {

// Only the coordinator borrows these views. Workers may outlive the batch.
struct ToolBatch {
    std::span<const std::shared_ptr<const ToolBase>> tools;
    std::size_t maximum_parallel_calls;
    std::size_t maximum_output_bytes;
    std::chrono::seconds timeout;

    // Emit completions as they arrive. Return one model-facing output per
    // call in input order, including for errors, interruptions and timeouts.
    [[nodiscard]] std::expected<std::vector<CodexToolOutput>, std::string> run(std::span<const CodexToolCall> calls,
                                                                               std::stop_token stop_token,
                                                                               CodexEventEmitter* events,
                                                                               std::string_view turn_id) const;
};

}  // namespace microcodex::detail
