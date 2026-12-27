// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <chrono>
#include <cstddef>
#include <expected>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "libmicrocodex/conversations/history_items.h"
#include "libmicrocodex/hooks/execution.h"
#include "libmicrocodex/tools/declaration.h"
#include "libmicrocodex/turns/progress_events.h"

namespace microcodex::detail {

// Only the coordinator borrows these views. Workers may outlive the batch.
struct ToolBatch {
    std::span<const std::shared_ptr<const ToolBase>> tools;
    std::size_t maximum_parallel_calls;
    std::size_t maximum_output_bytes;
    std::chrono::seconds timeout;
    // Hears when a call starts and ends, unless it is null.
    CodexEventEmitter* events;

    // Emit completions as they arrive. Return one model-facing output per
    // call in input order, including for errors, interruptions and timeouts.
    [[nodiscard]] std::expected<std::vector<CodexToolOutput>, std::string> run(std::span<CodexToolCall> calls,
                                                                               Hooks& hooks,
                                                                               const HookTurn& turn) const;
};

}  // namespace microcodex::detail
