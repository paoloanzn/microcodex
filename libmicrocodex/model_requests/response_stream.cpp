// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <expected>
#include <initializer_list>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include "libmicrocodex/conversations/history_items.h"
#include "libmicrocodex/http.h"
#include "libmicrocodex/join_and_trim.h"
#include "libmicrocodex/json.h"
#include "libmicrocodex/login/oauth_sign_in.h"
#include "libmicrocodex/size_optimization.h"
#include "libmicrocodex/turns/codex_api.h"
#include "libmicrocodex/turns/context_compaction.h"
#include "libmicrocodex/turns/progress_events.h"

MICROCODEX_SIZE_BEGIN

namespace microcodex {

namespace {

constexpr std::string_view incomplete_response_prefix = "The Codex response was incomplete: ";

// State belongs to one HTTP attempt. Callbacks can accumulate a partial
// response and emit deltas, but have no access to the conversation history.
struct StreamState {
    CodexApiResponse response;
    std::vector<std::string> output_items;
    std::string fallback_text;
    std::string line_buffer;
    std::string event_data;
    std::string turn_state;
    std::string turn_id;
    CodexEventEmitter* events = nullptr;
    // From the Retry-After header, when it is a number of seconds.
    std::size_t retry_after = 0;
    bool rate_limited = false;
    bool unauthorized = false;
    bool completed = false;
};

void emitTextDelta(StreamState& state, const std::string_view text) {
    if (state.events == nullptr || text.empty()) {
        return;
    }
    state.events->emit({
        .type = CodexEventType::TextDelta,
        .turn_id = state.turn_id,
        .text = std::string(text),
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

std::expected<void, HttpError> receiveModelStream(const HttpRequest& request, StreamState& state) {
    auto response = performHttpRequest(request, receiveResponseBody, receiveResponseHeader, &state);
    if (!response) {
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
    if (!state.completed) return std::unexpected(HttpError{.message = "Codex stream closed before response.completed"});
    return {};
}

}  // namespace

std::vector<std::string> CodexApi::requestHeaders() const {
    const std::string window = concat({session_id_, ":", std::to_string(context_.turn_number - 1)});
    std::vector<std::string> headers;
    for (const auto& [name, value] : std::initializer_list<std::pair<std::string_view, std::string_view>>{
             {"Authorization: Bearer ", config_.access_token},
             {"Content-Type: ", "application/json"},
             {"Accept: ", "text/event-stream"},
             {"originator: ", "codex_cli_rs"},
             {"x-codex-beta-features: ", "remote_compaction_v2"},
             {"session-id: ", session_id_},
             {"thread-id: ", session_id_},
             {"x-client-request-id: ", session_id_},
             {"x-codex-window-id: ", window},
             {"ChatGPT-Account-ID: ", config_.account_id},
             // Keeps a turn's requests on the server that has its prompt cached.
             {"x-codex-turn-state: ", context_.turn_state},
         }) {
        if (!value.empty()) headers.push_back(concat({name, value}));
    }
    return headers;
}

void CodexApi::compactInBackground() {
    const std::size_t cut = context_.items.size();
    if (background_ || context_.background_tried || !server_compaction_ || cut <= context_.head ||
        !config_.compaction.backgroundDue(contextTokens())) {
        return;
    }
    auto body = buildRequestBody(context_.items, compaction_trigger_item);
    if (!body) return;
    context_.background_tried = true;
    background_ = std::make_unique<BackgroundCompaction>(cut, config_.endpoint, requestHeaders(), std::move(*body));
    // A failure is not reported or retried: compactContext() makes its own
    // request once the context has to be compacted.
    const auto run = [task = background_.get(), timeout = config_.idle_timeout_seconds](const std::stop_token& stop) {
        StreamState state;
        if (receiveModelStream({.method = HttpMethod::Post,
                                .url = task->endpoint,
                                .headers = task->headers,
                                .body = task->body,
                                .idle_timeout_seconds = timeout,
                                .total_timeout_seconds = 0,
                                .maximum_response_bytes = std::size_t{64} * 1024,
                                .stop_token = stop},
                               state)) {
            task->received = {.response = std::move(state.response), .output_items = std::move(state.output_items)};
        }
        task->done = true;
    };
    try {
        background_->thread = std::jthread(run);
    } catch (const std::system_error&) {
        background_.reset();
    }
}

std::expected<void, std::string> CodexApi::performRequest(const std::string& request_body,
                                                          const std::stop_token stop_token,
                                                          const std::string_view turn_id, const bool emit_events,
                                                          ModelResponse& received) {
    std::vector<std::string> headers = requestHeaders();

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
    bool renewed = false;
    for (unsigned attempt = 0;; ++attempt) {
        if (stop_token.stop_requested()) return std::unexpected(std::string(interrupted_message));
        StreamState state{.turn_id = std::string(turn_id), .events = emit_events ? events_ : nullptr};
        auto completed = receiveModelStream(request, state);
        // An access token expires after some days. Renew it once per request.
        if (state.unauthorized && !renewed) {
            renewed = true;
            const auto renewal = renewAccessToken(config_);
            if (renewal) {
                headers.front() = "Authorization: Bearer " + config_.access_token;
                continue;
            }
            completed.error().message += ". Could not renew the login: " + renewal.error();
        }
        // Retry this sampling round, never the tools that produced its input.
        // Once the stream has produced text or items we cannot replay it transparently.
        if (!completed && completed.error().retryable && attempt < (state.rate_limited ? 6U : 3U) &&
            state.response.text.empty() && state.output_items.empty() && !state.completed) {
            std::mutex mutex;
            std::unique_lock lock(mutex);
            std::condition_variable_any wake;
            wake.wait_for(lock, stop_token,
                          std::chrono::seconds(std::clamp<std::size_t>(state.retry_after, 1U << attempt, 60)),
                          [] { return false; });
            continue;
        }
        received = {.response = std::move(state.response),
                    .output_items = std::move(state.output_items),
                    .turn_state = std::move(state.turn_state)};
        turn_record_.new_tokens += received.response.new_tokens;
        if (completed) return {};
        if (stop_token.stop_requested()) return std::unexpected(std::string(interrupted_message));
        return std::unexpected(std::move(completed.error().message));
    }
}

}  // namespace microcodex

MICROCODEX_SIZE_END
