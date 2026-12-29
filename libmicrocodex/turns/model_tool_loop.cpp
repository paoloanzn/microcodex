// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#include <chrono>
#include <cstddef>
#include <cstring>
#include <expected>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "libmicrocodex/conversations/history_items.h"
#include "libmicrocodex/error_return.h"
#include "libmicrocodex/hooks/execution.h"
#include "libmicrocodex/model_requests/response_stream.h"
#include "libmicrocodex/size_optimization.h"
#include "libmicrocodex/turns/codex_api.h"
#include "libmicrocodex/turns/progress_events.h"
#include "libmicrocodex/turns/tool_batches.h"

MICROCODEX_SIZE_BEGIN

namespace microcodex {

namespace {

std::expected<void, std::string> executeBatch(const CodexApiConfig& config, CodexEventEmitter* events, Hooks& hooks,
                                              const HookTurn& turn, const std::span<CodexToolCall> calls,
                                              std::vector<std::string>& items) {
    const detail::ToolBatch batch{.tools = config.tools,
                                  .maximum_parallel_calls = config.maximum_parallel_tool_calls,
                                  .maximum_output_bytes = config.maximum_tool_output_bytes,
                                  .timeout = std::chrono::seconds(config.tool_execution_timeout_seconds),
                                  .events = events};
    TRY(results, batch.run(calls, hooks, turn));

    // Append the complete batch before observing cancellation. Function
    // calls must stay paired with outputs, including explicit
    // interruption outputs, so a later turn can safely continue.
    for (const CodexToolOutput& result : results) items.push_back(toolOutputItem(result));
    return {};
}

// A blocked Stop, an unfinished response and a batch of tool calls all need
// another model request. Their number is not limited.
struct TurnRounds {
    bool started = false;
    bool stop_active = false;
    CodexEventEmitter* events = nullptr;

    std::expected<bool, std::string> advance(const CodexApiConfig& config, Hooks& hooks, const HookTurn& turn,
                                             CodexApiResponse& response, std::vector<std::string>& items) {
        if (response.tool_calls.empty() && !response.unfinished) {
            if (!hooks.continueAfterStop(turn, response.text, stop_active, items)) return false;
            stop_active = true;
        }
        started = true;
        if (!response.tool_calls.empty())
            TRY_VOID(executeBatch(config, events, hooks, turn, response.tool_calls, items));
        return true;
    }
};

}  // namespace

std::expected<CodexApiResponse, std::string> CodexApi::requestWithToolExecution(const std::stop_token stop_token,
                                                                                const std::string_view turn_id,
                                                                                std::size_t& turn_start,
                                                                                const std::string_view snapshot) {
    CodexApiResponse complete_response;
    TurnRounds rounds{.events = events_};
    bool retried_context_limit = false;
    const auto turn = hookTurn(turn_id, stop_token);

    while (true) {
        if (stop_token.stop_requested()) {
            return std::unexpected(std::string(interrupted_message));
        }

        if (hooks_.configured()) hooks_.appendContext(turn, context_.items);
        // Every call in the turn has its output here, so a crash from now on
        // leaves a turn that can be continued.
        if (conversation_file_) {
            const auto turn_items = std::span<const std::string>(context_.items).subspan(turn_start);
            conversation_file_->keepRunningTurn(context_.turn_number, turn_id, compacted_turn_items_, turn_items,
                                                snapshot);
        }
        auto response = request(stop_token, turn_id);
        if (!response && !retried_context_limit && isContextLimitError(response.error())) {
            const std::size_t cut = rounds.started ? context_.items.size() : turn_start;
            TRY_VOID(compactContext(stop_token, turn_start, cut, Compaction::Overflow));
            retried_context_limit = true;
            continue;
        }
        if (!response && removeRefusedImages(response.error(), context_.items, turn_start)) {
            emitEvent(CodexEventType::Notice, turn_id, "The server refused an image: " + response.error());
            continue;
        }
        if (!response) return std::unexpected(response.error());

        complete_response.text += response->text;
        complete_response.input_tokens = response->input_tokens;
        complete_response.tool_calls.insert(complete_response.tool_calls.end(), response->tool_calls.begin(),
                                            response->tool_calls.end());
        // A final answer wins a concurrent interrupt unless a Stop hook still has work to do.
        if (response->tool_calls.empty() && !response->unfinished && !hooks_.configured()) return complete_response;
        TRY(more, rounds.advance(config_, hooks_, turn, *response, context_.items));
        if (stop_token.stop_requested()) return std::unexpected(std::string(interrupted_message));
        if (!more) return complete_response;
        // After the batch, so every call stays next to its output.
        readSteer(turn);
        TRY_VOID(compactContext(stop_token, turn_start, context_.items.size(), Compaction::Check));
        compactInBackground();
    }
}

std::expected<CodexApiResponse, std::string> CodexApi::request(const std::stop_token stop_token,
                                                               const std::string_view turn_id) {
    TRY(request_body, buildRequestBody(context_.items));

    ModelResponse received;
    auto completed = performRequest(request_body, stop_token, turn_id, true, received);
    // User cancellation, API response limits, and remote/transport
    // failures leave useful model output that the next turn must
    // see in order to continue.
    if (!completed && !stop_token.stop_requested() && !isResumableError(completed.error())) {
        return std::unexpected(std::move(completed.error()));
    }
    // The server names itself once per turn.
    if (context_.turn_state.empty()) context_.turn_state = std::move(received.turn_state);
    bool has_assistant_message = false;
    for (std::string& item : received.output_items) {
        has_assistant_message = has_assistant_message || responseItemType(item) == "message";
        context_.items.push_back(std::move(item));
    }
    if (completed) {
        // The output is part of the next input.
        if (received.response.input_tokens != 0) {
            context_.reported_tokens = received.response.input_tokens + received.response.output_tokens;
            context_.reported_items = context_.items.size();
        }
        return std::move(received.response);
    }
    if (!received.response.text.empty() && !has_assistant_message) {
        context_.items.push_back(assistantMessageItem(received.response.text));
    }
    return std::unexpected(std::move(completed.error()));
}

std::expected<void, std::string> CodexApi::performRequest(const std::string& request_body,
                                                          const std::stop_token stop_token,
                                                          const std::string_view turn_id, const bool emit_events,
                                                          ModelResponse& received) {
    const std::pair turn(this, turn_id);
    const auto show = [](const void* context, const std::string_view text) {
        const auto& [api, id] = *static_cast<const std::pair<CodexApi*, std::string_view>*>(context);
        api->emitEvent(CodexEventType::TextDelta, id, text);
    };
    auto completed =
        streamModelResponse({.endpoint = config_.endpoint,
                             .headers = requestHeaders(),
                             .body = request_body,
                             .idle_timeout_seconds = config_.idle_timeout_seconds,
                             .stop_token = stop_token},
                            config_.access_token, config_.account_id,
                            emit_events ? TextListener{.receive = show, .context = &turn} : TextListener{}, received);
    turn_record_.new_tokens += received.response.new_tokens;
    if (!completed && stop_token.stop_requested()) return std::unexpected(std::string(interrupted_message));
    return completed;
}

}  // namespace microcodex

MICROCODEX_SIZE_END
