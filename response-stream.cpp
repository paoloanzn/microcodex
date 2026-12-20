// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#include <cctype>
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

using microcodex::json::findJsonMember;
using microcodex::json::jsonStringMember;
using microcodex::json::requiredJsonString;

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

// Returns object[key], or nullopt when the member is missing or the object
// cannot be parsed. Used where a missing value only selects a fallback.
std::optional<std::string_view> optionalMember(const std::string_view object, const std::string_view key) {
    auto member = findJsonMember(object, key);
    if (!member) return std::nullopt;
    return *member;
}

// Returns the string object[key], or nullopt when it is missing or invalid.
std::optional<std::string> optionalStringMember(const std::string_view object, const std::string_view key) {
    auto member = jsonStringMember(object, key);
    if (!member) return std::nullopt;
    return std::move(*member);
}

// Names a string member of a nested object: object[outer][key].
struct NestedMember {
    std::string_view outer;
    std::string_view key;
};

// Returns object[outer][key] as a string when every level is present.
std::optional<std::string> nestedStringMember(const std::string_view object, const NestedMember& member) {
    const std::optional<std::string_view> nested = optionalMember(object, member.outer);
    if (!nested) return std::nullopt;
    return optionalStringMember(*nested, member.key);
}

std::expected<void, std::string> handleOutputTextDelta(const std::string_view data, StreamState& state) {
    auto delta = requiredJsonString(data, "delta");
    if (!delta) {
        return std::unexpected(delta.error());
    }
    state.response.text += *delta;
    emitTextDelta(state, *delta);
    return {};
}

std::expected<void, std::string> handleOutputItemDone(const std::string_view data, StreamState& state) {
    auto item = findJsonMember(data, "item");
    if (!item) {
        return std::unexpected(item.error());
    }
    const std::optional<std::string_view>& item_member = *item;
    if (!item_member) {
        return std::unexpected("response.output_item.done has no item");
    }

    // Keep the exact response item. Since requests use store=false, the
    // next sampling request must replay model messages, reasoning, and
    // function calls exactly as the server returned them.
    const std::string_view item_json = *item_member;
    state.output_items.emplace_back(item_json);

    auto item_type = requiredJsonString(item_json, "type");
    if (!item_type) {
        return std::unexpected(item_type.error());
    }
    if (*item_type == "function_call") {
        auto call_id = requiredJsonString(item_json, "call_id");
        auto name = requiredJsonString(item_json, "name");
        auto arguments = requiredJsonString(item_json, "arguments");
        if (!call_id || !name || !arguments) {
            return std::unexpected("Invalid function_call response item");
        }
        state.response.tool_calls.push_back(
            {.call_id = std::move(*call_id), .name = std::move(*name), .arguments = std::move(*arguments)});
    } else if (*item_type == "message") {
        auto message = microcodex::responseMessage(item_json);
        if (!message) {
            return std::unexpected(message.error());
        }
        const auto& message_value = *message;
        if (message_value) {
            state.fallback_text += message_value->text;
        }
    }
    return {};
}

std::expected<void, std::string> handleResponseCompleted(const std::string_view data, StreamState& state) {
    auto response = findJsonMember(data, "response");
    if (!response) {
        return std::unexpected(response.error());
    }
    const std::optional<std::string_view>& response_json = *response;
    if (!response_json) {
        return std::unexpected("response.completed has no response");
    }

    // Some compatible endpoints omit output_text.delta and provide
    // only the final message item. Emit that fallback exactly once.
    if (state.response.text.empty() && !state.fallback_text.empty()) {
        state.response.text = state.fallback_text;
        emitTextDelta(state, state.fallback_text);
    }
    if (const std::optional<std::string_view> usage = optionalMember(*response_json, "usage")) {
        if (const std::optional<std::string_view> input_tokens = optionalMember(*usage, "input_tokens")) {
            state.response.input_tokens = microcodex::json::unsignedInteger<std::size_t>(*input_tokens).value_or(0);
        }
    }
    state.completed = true;
    return {};
}

std::string responseFailedMessage(const std::string_view data) {
    if (const std::optional<std::string_view> response = optionalMember(data, "response")) {
        if (std::optional<std::string> message = nestedStringMember(*response, {.outer = "error", .key = "message"})) {
            return std::move(*message);
        }
    }
    return "The Codex response failed";
}

std::string responseIncompleteMessage(const std::string_view data) {
    std::string reason = "unknown reason";
    if (const std::optional<std::string_view> response = optionalMember(data, "response")) {
        if (std::optional<std::string> value =
                nestedStringMember(*response, {.outer = "incomplete_details", .key = "reason"})) {
            reason = std::move(*value);
        }
    }
    return std::string(incomplete_response_prefix) + reason;
}

std::string errorEventMessage(const std::string_view data) {
    if (std::optional<std::string> message = nestedStringMember(data, {.outer = "error", .key = "message"})) {
        return std::move(*message);
    }
    if (std::optional<std::string> message = optionalStringMember(data, "message")) {
        return std::move(*message);
    }
    return "The Codex API returned an error event";
}

std::expected<void, std::string> handleEvent(const std::string_view data, StreamState& state) {
    if (data.empty() || data == "[DONE]") {
        return {};
    }

    auto type = requiredJsonString(data, "type");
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
        auto result = handleSseLine(state.line_buffer, state);
        state.line_buffer.clear();
        if (!result) return result;
        bytes.remove_prefix(newline + 1);
    }
    return {};
}

std::expected<void, std::string> finishSse(StreamState& state) {
    if (!state.line_buffer.empty()) {
        auto line = handleSseLine(state.line_buffer, state);
        state.line_buffer.clear();
        if (!line) {
            return line;
        }
    }
    return finishEvent(state);
}

std::string trim(std::string_view value) {
    while (!value.empty() && (std::isspace(static_cast<unsigned char>(value.front())) != 0)) {
        value.remove_prefix(1);
    }
    while (!value.empty() && (std::isspace(static_cast<unsigned char>(value.back())) != 0)) {
        value.remove_suffix(1);
    }
    return std::string(value);
}

bool equalsIgnoringCase(const std::string_view left, const std::string_view right) {
    if (left.size() != right.size()) {
        return false;
    }
    for (std::size_t index = 0; index < left.size(); ++index) {
        if (std::tolower(static_cast<unsigned char>(left[index])) !=
            std::tolower(static_cast<unsigned char>(right[index]))) {
            return false;
        }
    }
    return true;
}

std::expected<void, std::string> receiveResponseHeader(const std::string_view line, void* user_data) {
    auto& state = *static_cast<StreamState*>(user_data);
    const std::size_t colon = line.find(':');
    if (colon != std::string_view::npos && equalsIgnoringCase(line.substr(0, colon), "x-codex-turn-state")) {
        state.turn_state = trim(line.substr(colon + 1));
    }
    return {};
}

std::string responseErrorMessage(const std::string_view body, const long status) {
    std::string prefix = "Codex API returned HTTP " + std::to_string(status);
    if (const std::optional<std::string> message = nestedStringMember(body, {.outer = "error", .key = "message"})) {
        return concat({prefix, ": ", *message});
    }
    if (const std::optional<std::string> detail = optionalStringMember(body, "detail")) {
        return concat({prefix, ": ", *detail});
    }
    return prefix;
}

std::expected<void, microcodex::HttpError> receiveModelStream(const microcodex::HttpRequest& request,
                                                              StreamState& state) {
    auto response = microcodex::performHttpRequest(request, receiveResponseBody, receiveResponseHeader, &state);
    if (!response) return std::unexpected(std::move(response.error()));
    const long status = response->status;
    if (status < 200 || status >= 300) {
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
