// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#include "libmicrocodex/model_requests/response_stream.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <expected>
#include <initializer_list>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "libmicrocodex/conversations/history_items.h"
#include "libmicrocodex/error_return.h"
#include "libmicrocodex/http.h"
#include "libmicrocodex/join_and_trim.h"
#include "libmicrocodex/json.h"
#include "libmicrocodex/login/saved_credentials.h"
#include "libmicrocodex/size_optimization.h"

MICROCODEX_SIZE_BEGIN

namespace microcodex {

namespace {

constexpr std::string_view incomplete_response_prefix = "The Codex response was incomplete: ";
constexpr std::string_view stream_closed_message = "Codex stream closed before response.completed";

// State belongs to one HTTP attempt. Callbacks can accumulate a partial
// response and emit deltas, but have no access to the conversation history.
struct StreamState {
    CodexApiResponse response;
    std::vector<std::string> output_items;
    std::string fallback_text;
    std::string line_buffer;
    std::string event_data;
    std::string turn_state;
    TextListener listener{};
    // From the Retry-After header, when it is a number of seconds.
    std::size_t retry_after = 0;
    bool rate_limited = false;
    bool unauthorized = false;
    bool completed = false;
};

void emitTextDelta(const StreamState& state, const std::string_view text) {
    if (state.listener.receive != nullptr && !text.empty()) state.listener.receive(state.listener.context, text);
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

    TRY(call, responseToolCall(*item));
    if (call) state.response.tool_calls.push_back(std::move(*call));
    TRY(message, responseMessage(*item));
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
    const auto tokens = [&response](const std::initializer_list<std::string_view> path) {
        return json::unsignedInteger<std::size_t>(json::valueAt(*response, path).value_or("")).value_or(0);
    };
    state.response.input_tokens = tokens({"usage", "input_tokens"});
    state.response.new_tokens =
        state.response.input_tokens + tokens({"usage", "output_tokens"}) -
        std::min(state.response.input_tokens, tokens({"usage", "input_tokens_details", "cached_tokens"}));
    state.response.unfinished = json::valueAt(*response, {"end_turn"}) == "false";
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
    if (*type == "response.failed") {
        state.rate_limited = json::stringAt(data, {"response", "error", "code"}) == "rate_limit_exceeded";
        return std::unexpected(responseFailedMessage(data));
    }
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
    if (colon == std::string_view::npos) return {};
    const std::string_view name = line.substr(0, colon);
    const std::string_view value = trim(line.substr(colon + 1));
    if (equalsIgnoringCase(name, "x-codex-turn-state")) state.turn_state = value;
    if (equalsIgnoringCase(name, "retry-after"))
        state.retry_after = json::unsignedInteger<std::size_t>(value).value_or(0);
    return {};
}

std::string responseErrorMessage(const std::string_view body, const long status) {
    std::string message = "Codex API returned HTTP " + std::to_string(status);
    std::optional<std::string> reason = json::stringAt(body, {"error", "message"});
    if (!reason) reason = json::stringAt(body, {"detail"});
    if (reason) message += ": " + *reason;
    return message;
}

std::expected<void, HttpError> receiveModelStream(const ModelRequest& request, StreamState& state) {
    auto response = performHttpRequest(
        {
            .method = HttpMethod::Post,
            .url = request.endpoint,
            .headers = request.headers,
            .body = request.body,
            .idle_timeout_seconds = request.idle_timeout_seconds,
            .total_timeout_seconds = 0,
            .maximum_response_bytes = std::size_t{64} * 1024,
            .stop_token = request.stop_token,
        },
        receiveResponseBody, receiveResponseHeader, &state);
    if (!response) {
        // The reply is whole, so losing the connection after it changes nothing.
        if (state.completed && response.error().retryable) return {};
        response.error().retryable |= state.rate_limited;
        return std::unexpected(std::move(response.error()));
    }
    if (!response->succeeded()) {
        const long status = response->status;
        state.unauthorized = status == 401;
        // A used-up plan or balance does not come back within a retry.
        const std::string_view body = response->body;
        state.rate_limited = status == 429 && !body.contains("\"usage_") && !body.contains("\"insufficient_quota\"");
        return std::unexpected(HttpError{
            .message = responseErrorMessage(response->body, status),
            .retryable = state.rate_limited || status == 500 || status == 502 || status == 503 || status == 504});
    }
    auto final_event = finishSse(state);
    if (!final_event) return std::unexpected(HttpError{.message = std::move(final_event.error())});
    if (!state.completed)
        return std::unexpected(HttpError{.message = std::string(stream_closed_message), .retryable = true});
    return {};
}

}  // namespace

std::expected<void, std::string> streamModelResponse(const ModelRequest& request, ModelResponse& received) {
    StreamState state;
    auto completed = receiveModelStream(request, state);
    if (!completed) return std::unexpected(std::move(completed.error().message));
    received = {.response = std::move(state.response),
                .output_items = std::move(state.output_items),
                .turn_state = std::move(state.turn_state)};
    return {};
}

std::expected<void, std::string> streamModelResponse(ModelRequest request, std::string& access_token,
                                                     const std::string_view account_id, const TextListener listener,
                                                     ModelResponse& received) {
    bool renewed = false;
    for (unsigned attempt = 0;; ++attempt) {
        if (request.stop_token.stop_requested()) return std::unexpected("The request was interrupted");
        StreamState state{.listener = listener};
        auto completed = receiveModelStream(request, state);
        // An access token expires after some days. Renew it once per request.
        if (state.unauthorized && !renewed) {
            renewed = true;
            const auto renewal = renewAccessToken(access_token, account_id);
            if (renewal) {
                request.headers.front() = "Authorization: Bearer " + access_token;
                continue;
            }
            completed.error().message += ". Could not renew the login: " + renewal.error();
        }
        const bool retry = !completed && completed.error().retryable && attempt < (state.rate_limited ? 6U : 3U);
        if (retry && !state.response.text.empty() && listener.restart != nullptr)
            listener.restart(listener.context, completed.error().message);
        // An attempt that brought nothing does not replace the part of the
        // reply that an earlier one did, which the user has seen.
        if (completed || !state.response.text.empty() || !state.output_items.empty()) {
            received = {.response = std::move(state.response),
                        .output_items = std::move(state.output_items),
                        .turn_state = std::move(state.turn_state)};
        }
        // Retry this sampling round, never the tools that produced its input.
        // The tool calls of a cut reply have not run, so it can start over.
        if (retry) {
            std::mutex mutex;
            std::unique_lock lock(mutex);
            std::condition_variable_any wake;
            wake.wait_for(lock, request.stop_token,
                          std::chrono::seconds(std::clamp<std::size_t>(state.retry_after, 1U << attempt, 60)),
                          [] { return false; });
            continue;
        }
        if (completed) return {};
        return std::unexpected(std::move(completed.error().message));
    }
}

bool isContextLimitError(const std::string_view error) {
    return error.contains("context window") || error.contains("context_length") || error.contains("maximum context");
}

bool isResumableError(const std::string_view error) {
    return error == concat({incomplete_response_prefix, "max_output_tokens"}) || error == stream_closed_message ||
           error.starts_with("HTTP request failed: ") || error.starts_with("Codex API returned HTTP 5") ||
           error.starts_with("Codex API returned HTTP 429");
}

}  // namespace microcodex

MICROCODEX_SIZE_END
