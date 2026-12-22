// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <expected>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "api.h"
#include "concat.h"
#include "event-emitter.h"
#include "http.h"
#include "json.h"
#include "response-item.h"
#include "size-policy.h"

MICROCODEX_SIZE_BEGIN

namespace {

using microcodex::concat;
namespace json = microcodex::json;

constexpr std::string_view incomplete_response_prefix = "The Codex response was incomplete: ";

// State belongs to one HTTP attempt. Callbacks can accumulate a partial
// response and emit deltas, but have no access to the conversation history.
struct StreamState {
    microcodex::CodexApiResponse response;
    std::vector<std::string> output_items;
    std::string fallback_text;
    std::string line_buffer;
    std::string event_data;
    std::string turn_state;
    std::string turn_id;
    microcodex::CodexEventEmitter* events = nullptr;
    bool completed = false;
};

void emitTextDelta(StreamState& state, const std::string_view text) {
    if (state.events == nullptr || text.empty()) {
        return;
    }
    state.events->emit({
        .type = microcodex::CodexEventType::TextDelta,
        .turn_id = state.turn_id,
        .call_id = {},
        .tool_name = {},
        .text = std::string(text),
        .edit = {},
    });
}

std::expected<void, std::string> handleOutputTextDelta(const std::string_view data, StreamState& state) {
    TRY(delta, json::requiredJsonString(data, "delta"));
    state.response.text += delta;
    emitTextDelta(state, delta);
    return {};
}

std::expected<void, std::string> handleOutputItemDone(const std::string_view data, StreamState& state) {
    TRY(item, json::findJsonMember(data, "item"));
    if (!item) return std::unexpected("response.output_item.done has no item");

    // Keep the exact response item. Since requests use store=false, the
    // next sampling request must replay model messages, reasoning, and
    // function calls exactly as the server returned them.
    state.output_items.emplace_back(*item);

    TRY(call, microcodex::responseToolCall(*item));
    if (call) state.response.tool_calls.push_back(std::move(*call));
    TRY(message, microcodex::responseMessage(*item));
    if (message) state.fallback_text += message->text;
    return {};
}

std::expected<void, std::string> handleResponseCompleted(const std::string_view data, StreamState& state) {
    TRY(response, json::findJsonMember(data, "response"));
    if (!response) return std::unexpected("response.completed has no response");

    // Some compatible endpoints omit output_text.delta and provide
    // only the final message item. Emit that fallback exactly once.
    if (state.response.text.empty() && !state.fallback_text.empty()) {
        state.response.text = state.fallback_text;
        emitTextDelta(state, state.fallback_text);
    }
    if (const auto input_tokens = json::valueAt(*response, {"usage", "input_tokens"})) {
        state.response.input_tokens = json::unsignedInteger<std::size_t>(*input_tokens).value_or(0);
    }
    state.completed = true;
    return {};
}

std::string responseFailedMessage(const std::string_view data) {
    return json::stringAt(data, {"response", "error", "message"}).value_or("The Codex response failed");
}

std::string responseIncompleteMessage(const std::string_view data) {
    return concat({incomplete_response_prefix,
                   json::stringAt(data, {"response", "incomplete_details", "reason"}).value_or("unknown reason")});
}

std::string errorEventMessage(const std::string_view data) {
    if (std::optional<std::string> message = json::stringAt(data, {"error", "message"})) return std::move(*message);
    return json::stringAt(data, {"message"}).value_or("The Codex API returned an error event");
}

std::expected<void, std::string> handleEvent(const std::string_view data, StreamState& state) {
    if (data.empty() || data == "[DONE]") {
        return {};
    }

    auto type = json::requiredJsonString(data, "type");
    if (!type) {
        return std::unexpected("Invalid Responses API event: " + type.error());
    }

    if (*type == "response.output_text.delta") return handleOutputTextDelta(data, state);
    if (*type == "response.output_item.done") return handleOutputItemDone(data, state);
    if (*type == "response.completed") return handleResponseCompleted(data, state);
    if (*type == "response.failed") return std::unexpected(responseFailedMessage(data));
    if (*type == "response.incomplete") return std::unexpected(responseIncompleteMessage(data));
    if (*type == "error") return std::unexpected(errorEventMessage(data));

    // Creation, progress, and metadata events do not affect this minimal
    // turn runner. Final response items above are the durable state.
    return {};
}

std::expected<void, std::string> finishEvent(StreamState& state) {
    if (state.event_data.empty()) {
        return {};
    }
    const std::string data = std::move(state.event_data);
    state.event_data.clear();
    return handleEvent(data, state);
}

std::expected<void, std::string> handleSseLine(std::string_view line, StreamState& state) {
    if (!line.empty() && line.back() == '\r') {
        line.remove_suffix(1);
    }
    if (line.empty()) {
        return finishEvent(state);
    }
    if (line.starts_with("data:")) {
        line.remove_prefix(5);
        if (!line.empty() && line.front() == ' ') {
            line.remove_prefix(1);
        }
        if (!state.event_data.empty()) {
            state.event_data += '\n';
        }
        state.event_data += line;
    }
    return {};
}

std::expected<void, std::string> receiveResponseBody(std::string_view bytes, void* user_data) {
    auto& state = *static_cast<StreamState*>(user_data);
    while (!bytes.empty()) {
        const std::size_t newline = bytes.find('\n');
        state.line_buffer += bytes.substr(0, newline);
        if (newline == std::string_view::npos) break;
        const auto handled = handleSseLine(state.line_buffer, state);
        state.line_buffer.clear();
        TRY_VOID(handled);
        bytes.remove_prefix(newline + 1);
    }
    return {};
}

std::expected<void, std::string> finishSse(StreamState& state) {
    if (!state.line_buffer.empty()) {
        const auto handled = handleSseLine(state.line_buffer, state);
        state.line_buffer.clear();
        TRY_VOID(handled);
    }
    return finishEvent(state);
}

std::expected<void, std::string> receiveResponseHeader(const std::string_view line, void* user_data) {
    auto& state = *static_cast<StreamState*>(user_data);
    const std::size_t colon = line.find(':');
    if (colon != std::string_view::npos &&
        microcodex::equalsIgnoringCase(line.substr(0, colon), "x-codex-turn-state")) {
        state.turn_state = microcodex::trim(line.substr(colon + 1));
    }
    return {};
}

std::string responseErrorMessage(const std::string_view body, const long status) {
    std::string message = "Codex API returned HTTP " + std::to_string(status);
    std::optional<std::string> reason = json::stringAt(body, {"error", "message"});
    if (!reason) reason = json::stringAt(body, {"detail"});
    if (reason) message += ": " + *reason;
    return message;
}

std::expected<void, microcodex::HttpError> receiveModelStream(const microcodex::HttpRequest& request,
                                                              StreamState& state) {
    auto response = microcodex::performHttpRequest(request, receiveResponseBody, receiveResponseHeader, &state);
    if (!response) return std::unexpected(std::move(response.error()));
    if (!response->succeeded()) {
        const long status = response->status;
        return std::unexpected(
            microcodex::HttpError{.message = responseErrorMessage(response->body, status),
                                  .retryable = status == 500 || status == 502 || status == 503 || status == 504});
    }
    auto final_event = finishSse(state);
    if (!final_event) return std::unexpected(microcodex::HttpError{.message = std::move(final_event.error())});
    if (!state.completed)
        return std::unexpected(microcodex::HttpError{.message = "Codex stream closed before response.completed"});
    return {};
}

}  // namespace

namespace microcodex {

std::expected<CodexApi::ModelResponse, std::string> CodexApi::performRequest(const std::string& request_body,
                                                                             const std::stop_token stop_token,
                                                                             const std::string_view turn_id,
                                                                             const bool emit_events,
                                                                             ModelResponse* partial_response) const {
    std::vector<std::string> headers{
        "Authorization: Bearer " + config_.access_token,
        "Content-Type: application/json",
        "Accept: text/event-stream",
        "originator: codex_cli_rs",
        "session-id: " + session_id_,
        "thread-id: " + session_id_,
        "x-client-request-id: " + session_id_,
        concat({"x-codex-window-id: ", session_id_, ":", std::to_string(turn_number_ - 1)}),
    };
    if (!config_.account_id.empty()) headers.push_back("ChatGPT-Account-ID: " + config_.account_id);
    if (emit_events && !turn_state_.empty()) headers.push_back("x-codex-turn-state: " + turn_state_);

    const HttpRequest request{
        .method = HttpMethod::Post,
        .url = config_.endpoint,
        .headers = headers,
        .body = request_body,
        .idle_timeout_seconds = config_.idle_timeout_seconds,
        .total_timeout_seconds = 0,
        .maximum_response_bytes = std::size_t{64} * 1024,
        .stop_token = stop_token,
    };
    constexpr unsigned maximum_retries = 3;
    for (unsigned attempt = 0;; ++attempt) {
        if (stop_token.stop_requested()) return std::unexpected(std::string(interrupted_message));
        StreamState state{.turn_id = std::string(turn_id), .events = emit_events ? events_ : nullptr};
        auto received = receiveModelStream(request, state);
        // Retry this sampling round, never the tools that produced its input.
        // Once the stream has produced text or items we cannot replay it transparently.
        if (!received && received.error().retryable && attempt < maximum_retries && state.response.text.empty() &&
            state.output_items.empty() && !state.completed) {
            std::mutex mutex;
            std::unique_lock lock(mutex);
            std::condition_variable_any wake;
            wake.wait_for(lock, stop_token, std::chrono::seconds(1U << attempt), [] { return false; });
            continue;
        }
        ModelResponse result{.response = std::move(state.response),
                             .output_items = std::move(state.output_items),
                             .turn_state = std::move(state.turn_state)};
        if (received) return result;
        if (partial_response != nullptr) *partial_response = std::move(result);
        if (stop_token.stop_requested()) return std::unexpected(std::string(interrupted_message));
        return std::unexpected(std::move(received.error().message));
    }
}

}  // namespace microcodex

MICROCODEX_SIZE_END
