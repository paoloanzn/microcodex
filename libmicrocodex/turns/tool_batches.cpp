// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#include "libmicrocodex/turns/tool_batches.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <expected>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "libmicrocodex/conversations/history_items.h"
#include "libmicrocodex/error_return.h"
#include "libmicrocodex/hooks/discovery.h"
#include "libmicrocodex/hooks/execution.h"
#include "libmicrocodex/join_and_trim.h"
#include "libmicrocodex/size_optimization.h"
#include "libmicrocodex/tools/declaration.h"
#include "libmicrocodex/turns/progress_events.h"

MICROCODEX_SIZE_BEGIN

namespace microcodex::detail {
namespace {

using Clock = std::chrono::steady_clock;
using Result = std::expected<ToolResult, std::string>;
constexpr std::chrono::seconds tool_stop_grace_period(2);

std::string boundedToolOutput(std::string output, const std::size_t maximum_bytes) {
    if (maximum_bytes == 0 || output.size() <= maximum_bytes) return output;

    const std::string marker =
        concat({"\n... [tool output truncated from ", std::to_string(output.size()), " bytes] ...\n"});
    if (marker.size() >= maximum_bytes) {
        return marker.substr(0, maximum_bytes);
    }
    const std::size_t remaining = maximum_bytes - marker.size();
    const std::size_t head = remaining / 2;
    const std::size_t tail = remaining - head;
    return output.substr(0, head) + marker + output.substr(output.size() - tail);
}

std::expected<void, std::string> validateToolCalls(const std::span<const CodexToolCall> calls,
                                                   const std::size_t maximum_parallel_calls) {
    if (calls.empty()) {
        return std::unexpected("At least one tool call is required");
    }
    if (calls.size() > maximum_parallel_calls) {
        return std::unexpected("Codex requested more than the configured maximum number of parallel tool calls");
    }

    std::set<std::string_view> call_ids;
    for (const CodexToolCall& call : calls) {
        if (call.call_id.empty()) {
            return std::unexpected("Tool call ID cannot be empty");
        }
        if (call.name.empty()) {
            return std::unexpected("Tool name cannot be empty");
        }
        if (!call_ids.emplace(call.call_id).second) {
            return std::unexpected(concat({"Duplicate tool call ID '", call.call_id, "'"}));
        }
    }
    return {};
}

Result executeToolCall(const ToolBase* tool, const CodexToolCall& call, const std::stop_token token,
                       const std::size_t maximum_output_bytes) {
    try {
        if (token.stop_requested()) return std::unexpected("Tool execution interrupted");
        if (tool == nullptr) return std::unexpected(concat({"Unknown tool '", call.name, "'"}));
        auto result = tool->executeJson(call.arguments, token);
        if (token.stop_requested()) return std::unexpected("Tool execution interrupted");
        if (result) result->output = boundedToolOutput(std::move(result->output), maximum_output_bytes);
        return result;
    } catch (const std::exception& error) {
        return std::unexpected(std::string("Tool threw an exception: ") + error.what());
    } catch (...) {
        return std::unexpected("Tool threw an unknown exception");
    }
}

// Workers own their inputs and publish to a single slot each. Only the
// collector touches the event emitter, session views and thread handles.
struct Completion {
    Result result;
    std::exception_ptr failure;
    bool finished = false;

    Result take() {
        if (!failure) return std::move(result);
        try {
            std::rethrow_exception(failure);
        } catch (const std::exception& error) {
            return std::unexpected(std::string("Tool task failed: ") + error.what());
        } catch (...) {
            return std::unexpected("Tool task failed");
        }
    }
};

struct ToolBatchProgress {
    std::mutex mutex;
    std::condition_variable changed;
    std::vector<Completion> slots;
};

// No lambda capture: a worker that ignores its stop may outlive the session.
void runWorker(const std::stop_token token, const std::shared_ptr<ToolBatchProgress>& progress, const std::size_t index,
               const std::shared_ptr<const ToolBase>& tool, const CodexToolCall& call,
               const std::size_t maximum_output_bytes) {
    Completion& slot = progress->slots[index];
    try {
        slot.result = executeToolCall(tool.get(), call, token, maximum_output_bytes);
    } catch (...) {
        slot.failure = std::current_exception();
    }
    {
        const std::scoped_lock lock(progress->mutex);
        slot.finished = true;
    }
    progress->changed.notify_one();
}

// Only the coordinator advances these states. Once the execution deadline
// passes, even a cooperative exit counts as a timeout, never an interruption.
enum class Phase : std::uint8_t { Running, Stopping, Reported };
struct ToolTask {
    std::jthread worker;
    // The turn stop callback can use this handle concurrently with detach().
    std::stop_source stop{std::nostopstate};
    std::chrono::seconds timeout{0};
    std::optional<Clock::time_point> deadline;
    Phase phase = Phase::Running;
    bool succeeded = false;
    bool finished = false;
};

// Snapshot the finished flags together. Never call tool code (including
// stop callbacks), join, or emit events under the progress lock.
void waitForToolTasks(ToolBatchProgress& progress, const std::span<ToolTask> tasks) {
    std::optional<Clock::time_point> next;
    for (const auto& task : tasks) {
        if (task.phase == Phase::Reported || !task.deadline) continue;
        if (!next || *task.deadline < *next) next = task.deadline;
    }
    const auto ready = [&progress, tasks] {
        for (std::size_t index = 0; index < tasks.size(); ++index) {
            if (tasks[index].phase != Phase::Reported && progress.slots[index].finished) return true;
        }
        return false;
    };
    std::unique_lock lock(progress.mutex);
    if (next) {
        progress.changed.wait_until(lock, *next, ready);
    } else {
        progress.changed.wait(lock, ready);
    }
    for (std::size_t index = 0; index < tasks.size(); ++index) tasks[index].finished = progress.slots[index].finished;
}

void stopOverdueToolTasks(const std::span<ToolTask> tasks, const Clock::time_point now) {
    for (auto& task : tasks) {
        if (task.phase != Phase::Running || task.finished || !task.deadline || *task.deadline > now) continue;
        task.stop.request_stop();
        task.phase = Phase::Stopping;
        task.deadline = now + tool_stop_grace_period;
    }
}

CodexToolOutput toolOutput(const std::string& call_id, Result& result) {
    if (!result) return {.call_id = call_id, .output = "Error: " + result.error(), .image = {}};
    return {.call_id = call_id, .output = std::move(result->output), .image = std::move(result->image)};
}

std::vector<CodexToolOutput> collectOutputs(const std::span<ToolTask> tasks, ToolBatchProgress& progress,
                                            const std::span<const CodexToolCall> calls, CodexEventEmitter* events,
                                            const std::string_view turn_id) {
    std::vector<CodexToolOutput> outputs(calls.size());
    std::size_t remaining = tasks.size();
    const auto report = [&](const std::size_t index) {
        ToolTask& task = tasks[index];
        Result result = task.phase == Phase::Stopping
                            ? Result(std::unexpected(concat({"Tool execution timed out after ",
                                                             std::to_string(task.timeout.count()), " seconds"})))
                            : progress.slots[index].take();
        const auto& call = calls[index];
        auto& output = outputs[index];
        output = toolOutput(call.call_id, result);
        if (events != nullptr) {
            events->emit({.type = CodexEventType::ToolFinished,
                          .turn_id = std::string(turn_id),
                          .call_id = call.call_id,
                          .tool_name = call.name,
                          .text = output.output,
                          .edit = result ? std::move(result->edit) : nullptr,
                          .succeeded = result.has_value()});
        }
        task.succeeded = result.has_value();
        task.phase = Phase::Reported;
        --remaining;
    };

    while (remaining > 0) {
        waitForToolTasks(progress, tasks);
        const auto now = Clock::now();
        for (std::size_t index = 0; index < tasks.size(); ++index) {
            auto& task = tasks[index];
            if (task.phase == Phase::Reported || !task.finished) continue;
            if (task.worker.joinable()) task.worker.join();
            report(index);
        }
        stopOverdueToolTasks(tasks, now);
        for (std::size_t index = 0; index < tasks.size(); ++index) {
            auto& task = tasks[index];
            if (task.phase != Phase::Stopping || !task.deadline || *task.deadline > now) continue;
            // Its slot is still private to the worker. Report a synthetic
            // timeout without touching the result or blocking on destruction.
            task.worker.detach();
            report(index);
        }
    }
    return outputs;
}

// Keep the optional policy checks together, outside the tool worker loop.
void prepareCalls(const std::span<CodexToolCall> calls, Hooks& hooks, const HookTurn& turn,
                  const std::span<Completion> slots) {
    // Resolve each policy before starting any tool deadlines. Denials
    // occupy a normal result slot so call IDs always stay paired.
    for (std::size_t index = 0; index < calls.size(); ++index) {
        auto& call = calls[index];
        auto reason = hooks.run(turn, {.name = HookKind::PreToolUse, .tool = &call}, &call.arguments);
        if (!reason.empty()) {
            auto& slot = slots[index];
            slot.result = std::unexpected(std::move(reason));
            slot.finished = true;
        }
    }
}

void finishCalls(const std::span<const CodexToolCall> calls, Hooks& hooks, const HookTurn& turn,
                 const std::span<const ToolTask> tasks, const std::span<CodexToolOutput> outputs) {
    // ToolFinished reports what happened on disk. PostToolUse can
    // independently withhold that result from the next model request.
    for (std::size_t index = 0; index < calls.size(); ++index) {
        if (!tasks[index].succeeded) continue;
        auto& result = outputs[index];
        auto reason = hooks.run(turn, {.name = HookKind::PostToolUse, .tool = &calls[index], .output = result.output});
        if (!reason.empty()) result = {.call_id = std::move(result.call_id), .output = std::move(reason), .image = {}};
    }
}

}  // namespace

std::expected<std::vector<CodexToolOutput>, std::string> ToolBatch::run(const std::span<CodexToolCall> calls,
                                                                        Hooks& hooks, const HookTurn& turn) const {
    const auto turn_id = turn.turn;
    const auto& stop_token = turn.token;
    TRY_VOID(validateToolCalls(calls, maximum_parallel_calls));

    const auto progress = std::make_shared<ToolBatchProgress>();
    progress->slots.resize(calls.size());
    std::vector<ToolTask> tasks(calls.size());
    if (hooks.configured()) prepareCalls(calls, hooks, turn, progress->slots);
    try {
        for (std::size_t index = 0; index < calls.size(); ++index) {
            const CodexToolCall& call = calls[index];
            if (events != nullptr) {
                events->emit({.type = CodexEventType::ToolStarted,
                              .turn_id = std::string(turn_id),
                              .call_id = call.call_id,
                              .tool_name = call.name,
                              .text = call.arguments});
            }
            if (progress->slots[index].finished) continue;
            const auto found = std::ranges::find_if(
                tools, [&call](const auto& tool) { return tool != nullptr && tool->name() == call.name; });
            const std::shared_ptr<const ToolBase> tool = found == tools.end() ? nullptr : *found;
            ToolTask& task = tasks[index];
            task.timeout = tool ? tool->timeout().value_or(timeout) : timeout;
            if (task.timeout.count() > 0) task.deadline = Clock::now() + task.timeout;
            task.worker = std::jthread(runWorker, progress, index, tool, call, maximum_output_bytes);
            task.stop = task.worker.get_stop_source();
        }
    } catch (const std::exception& error) {
        return std::unexpected(std::string("Could not start parallel tool execution: ") + error.what());
    } catch (...) {
        return std::unexpected("Could not start parallel tool execution");
    }

    const std::stop_callback propagate_stop(stop_token, [&tasks] {
        for (auto& task : tasks) task.stop.request_stop();
    });
    auto outputs = collectOutputs(tasks, *progress, calls, events, turn_id);
    if (hooks.configured()) finishCalls(calls, hooks, turn, tasks, outputs);
    return outputs;
}

}  // namespace microcodex::detail

MICROCODEX_SIZE_END
