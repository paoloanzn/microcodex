// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <expected>
#include <initializer_list>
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
#include "model-catalog.h"
#include "oauth.h"
#include "response-item.h"
#include "size-policy.h"

MICROCODEX_SIZE_BEGIN

namespace microcodex {

namespace {

constexpr std::string_view incomplete_response_prefix = "The response was incomplete: ";

// Messages streams deliver one content block at a time. A tool input is not
// executable until its final JSON fragment and the message stop have arrived.
struct ContentBlock {
    std::string type;
    std::string id;
    std::string name;
    std::string data;
    std::string signature;
    std::size_t text_start = 0;
};

// Messages usage is cumulative. A later event can replace just one count.
struct MessageUsage {
    std::size_t input = 0;
    std::size_t created = 0;
    std::size_t cached = 0;
    std::size_t output = 0;

    void update(const std::string_view usage, AgentResponse& response) {
        json::Reader tokens(usage);
        input = tokens.optionalNumber("input_tokens").value_or(input);
        created = tokens.optionalNumber("cache_creation_input_tokens").value_or(created);
        cached = tokens.optionalNumber("cache_read_input_tokens").value_or(cached);
        output = tokens.optionalNumber("output_tokens").value_or(output);
        response.input_tokens = input + created + cached;
        response.new_tokens = input + created + output;
    }
};

struct StreamEvent {
    std::string_view type;
    std::string_view data;
};

// State belongs to one HTTP attempt. Callbacks can accumulate a partial
// response and emit deltas, but have no access to the conversation history.
struct StreamState {
    Provider provider;
    // Only the Messages decoder needs an open block.
    std::optional<ContentBlock> block;
    MessageUsage usage;
    std::size_t next_block = 0;
    bool invalid_tool = false;
    AgentResponse response;
    std::vector<std::string> output_items;
    std::string fallback_text;
    // Completed data fields followed by the current, possibly partial line.
    std::string event_data;
    std::size_t line_start = 0;
    std::string turn_state;
    std::string turn_id;
    AgentEventEmitter* events = nullptr;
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
        .type = AgentEventType::TextDelta,
        .turn_id = state.turn_id,
        .text = std::string(text),
    });
}

namespace openai {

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
    if (message && state.response.text.empty()) appendText(state.fallback_text, std::move(message->text));
    return {};
}

std::expected<void, std::string> handleResponseCompleted(const std::string_view data, StreamState& state) {
    TRY(response, json::findJsonMember(data, "response"));
    if (!response) return std::unexpected("response.completed has no response");

    // Some compatible endpoints omit output_text.delta and provide
    // only the final message item. Emit that fallback exactly once.
    if (state.response.text.empty() && !state.fallback_text.empty()) {
        state.response.text = std::move(state.fallback_text);
        emitTextDelta(state, state.response.text);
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

std::expected<void, std::string> decode(StreamState& state, const StreamEvent& event) {
    const auto& [type, data] = event;
    if (type == "response.output_text.delta") return handleOutputTextDelta(data, state);
    if (type == "response.output_item.done") return handleOutputItemDone(data, state);
    if (type == "response.completed") return handleResponseCompleted(data, state);
    if (type == "response.failed") {
        state.rate_limited = json::stringAt(data, {"response", "error", "code"}) == "rate_limit_exceeded";
        return std::unexpected(responseFailedMessage(data));
    }
    if (type == "response.incomplete") return std::unexpected(responseIncompleteMessage(data));
    if (type == "error") return std::unexpected(errorEventMessage(data));
    return {};
}
}  // namespace openai

namespace anthropic {

void finishBlock(StreamState& state, ContentBlock& block) {
    if (block.type == "text") {
        const auto text = std::string_view(state.response.text).substr(block.text_start);
        if (!text.empty()) state.output_items.push_back(assistantMessageItem(text));
    } else if (block.type == "tool_use") {
        if (block.data.empty()) block.data = "{}";
        // Streamed arguments can span lines. Both the JSONL record and the
        // checksum on replay need the compact form, not the raw fragments.
        auto parsed = json::compactObject(block.data);
        if (!parsed) {
            // A max_tokens stop can cut JSON in half. Wait for the stop
            // reason before treating this as a malformed stream.
            state.invalid_tool = true;
            return;
        }
        auto& input = *parsed;
        state.output_items.push_back(
            json::object(R"({"type":"tool_use","id":$,"name":$,"input":$})", block.id, block.name, json::Raw{input}));
        state.response.tool_calls.push_back({.call_id = std::move(block.id),
                                             .name = std::string(microcodex::anthropic::toolName(block.name, false)),
                                             .arguments = std::move(input)});
    } else if (block.type == "thinking") {
        state.output_items.push_back(
            json::object(R"({"type":"thinking","thinking":$,"signature":$})", block.data, block.signature));
    } else if (block.type == "redacted_thinking") {
        state.output_items.push_back(json::object(R"({"type":"redacted_thinking","data":$})", block.data));
    }
}

std::expected<void, std::string> startBlock(StreamState& state, const std::string_view data) {
    if (state.block) return std::unexpected("Overlapping content blocks");
    json::Reader item(data);
    auto& block = state.block.emplace();
    block.type = item.string("type");
    if (block.type == "tool_use") {
        block.id = item.string("id");
        block.name = item.string("name");
        if (const auto input = item.optionalValue("input"); input && *input != "{}") block.data = *input;
    } else if (block.type == "thinking") {
        block.data = item.optionalString("thinking").value_or("");
        block.signature = item.optionalString("signature").value_or("");
    } else if (block.type == "redacted_thinking") {
        block.data = item.string("data");
    } else if (block.type == "text") {
        block.text_start = state.response.text.size();
        const auto text = item.optionalString("text").value_or("");
        state.response.text += text;
        emitTextDelta(state, text);
    }
    if (item.failed()) return item.error();
    return {};
}

std::expected<void, std::string> content(StreamState& state, const StreamEvent& event) {
    json::Reader reader(event.data);
    const auto index = reader.number("index");
    if (reader.failed()) return reader.error();
    if (index != state.next_block) return std::unexpected("Unexpected content block index");
    if (event.type == "content_block_start") return startBlock(state, reader.value("content_block"));
    if (!state.block) return std::unexpected("Missing content block start");
    auto& block = *state.block;
    if (event.type == "content_block_stop") {
        finishBlock(state, block);
        state.block.reset();
        ++state.next_block;
        return {};
    }
    json::Reader delta(reader.value("delta"));
    const auto kind = delta.string("type");
    if (kind == "text_delta" && block.type == "text") {
        const auto text = delta.string("text");
        state.response.text += text;
        emitTextDelta(state, text);
    } else if (kind == "input_json_delta" && block.type == "tool_use") {
        block.data += delta.string("partial_json");
    } else if (kind == "thinking_delta" && block.type == "thinking") {
        block.data += delta.string("thinking");
    } else if (kind == "signature_delta" && block.type == "thinking") {
        block.signature += delta.string("signature");
    }
    if (delta.failed()) return delta.error();
    return {};
}

std::expected<void, std::string> decode(StreamState& state, const StreamEvent& event) {
    const auto& [type, data] = event;
    auto& response = state.response;
    if (type == "message_start") {
        state.usage.update(json::valueAt(data, {"message", "usage"}).value_or("{}"), response);
    } else if (type.starts_with("content_block_")) {
        return content(state, event);
    } else if (type == "message_delta") {
        state.usage.update(json::valueAt(data, {"usage"}).value_or("{}"), response);
        const auto reason = json::stringAt(data, {"delta", "stop_reason"});
        if (reason == "max_tokens") return std::unexpected("The response was incomplete: max_output_tokens");
        response.unfinished = reason == "pause_turn";
    } else if (type == "message_stop") {
        if (state.block) return std::unexpected("Unfinished content block");
        if (state.invalid_tool) return std::unexpected("Invalid tool input");
        state.completed = true;
    } else if (type == "error") {
        const auto kind = json::stringAt(data, {"error", "type"});
        state.unauthorized = kind == "authentication_error";
        state.rate_limited = kind == "rate_limit_error" || kind == "overloaded_error";
        auto message = json::stringAt(data, {"error", "message"}).value_or("Anthropic stream failed");
        if (state.rate_limited || kind == "api_error") message = "Anthropic stream interrupted: " + message;
        return std::unexpected(std::move(message));
    }
    return {};
}
}  // namespace anthropic

std::expected<void, std::string> handleEvent(const std::string_view data, StreamState& state) {
    if (data.empty() || data == "[DONE]") return {};
    TRY(type, json::requiredJsonString(data, "type"));
    const StreamEvent event{.type = type, .data = data};
    if (state.provider == Provider::Anthropic) return anthropic::decode(state, event);
    return openai::decode(state, event);
}

std::expected<void, std::string> finishEvent(StreamState& state) {
    if (state.event_data.empty()) {
        return {};
    }
    // Decoders consume the view synchronously. Keep the allocation across
    // consecutive deltas instead of handing it off and freeing it each time.
    auto result = handleEvent(state.event_data, state);
    state.event_data.clear();
    state.line_start = 0;
    return result;
}

// Fold each data line into the same buffer as it arrives, even when the
// network splits the field name. Comments and other fields are discarded.
std::expected<void, std::string> finishSseLine(StreamState& state) {
    auto& data = state.event_data;
    const auto start = state.line_start;
    if (data.size() > start && data.back() == '\r') data.pop_back();
    const auto line = std::string_view(data).substr(start);
    if (line.empty()) return finishEvent(state);
    if (line.starts_with("data:")) {
        data.replace(start, line.starts_with("data: ") ? 6U : 5U, start == 0 ? "" : "\n");
    } else {
        data.resize(start);
    }
    state.line_start = data.size();
    return {};
}

std::expected<void, std::string> receiveResponseBody(std::string_view bytes, void* user_data) {
    auto& state = *static_cast<StreamState*>(user_data);
    while (!bytes.empty()) {
        const std::size_t newline = bytes.find('\n');
        state.event_data += bytes.substr(0, newline);
        if (newline == std::string_view::npos) break;
        TRY_VOID(finishSseLine(state));
        bytes.remove_prefix(newline + 1);
    }
    return {};
}

std::expected<void, std::string> finishSse(StreamState& state) {
    if (state.event_data.size() != state.line_start) TRY_VOID(finishSseLine(state));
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
    std::string message = "API returned HTTP " + std::to_string(status);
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
        return std::unexpected(HttpError{.message = responseErrorMessage(response->body, status),
                                         .retryable = state.rate_limited || status == 500 || status == 502 ||
                                                      status == 503 || status == 504 ||
                                                      (status == 529 && state.provider == Provider::Anthropic)});
    }
    auto final_event = finishSse(state);
    if (!final_event) return std::unexpected(HttpError{.message = std::move(final_event.error())});
    if (!state.completed)
        return std::unexpected(HttpError{.message = state.provider == Provider::OpenAI
                                                        ? "Codex stream closed before response.completed"
                                                        : "Anthropic stream closed before message_stop"});
    return {};
}

}  // namespace

std::vector<std::string> Agent::requestHeaders(const bool emit_events) const {
    std::vector<std::string> headers{"Authorization: Bearer " + config_.access_token, "Content-Type: application/json",
                                     "Accept: text/event-stream"};
    if (config_.provider == Provider::OpenAI) {
        headers.emplace_back("originator: codex_cli_rs");
        headers.push_back("session-id: " + session_id_);
        headers.push_back("thread-id: " + session_id_);
        headers.push_back("x-client-request-id: " + session_id_);
        headers.push_back(concat({"x-codex-window-id: ", session_id_, ":", std::to_string(context_.turn_number - 1)}));
        if (!config_.account_id.empty()) headers.push_back("ChatGPT-Account-ID: " + config_.account_id);
        if (emit_events && !context_.turn_state.empty())
            headers.push_back("x-codex-turn-state: " + context_.turn_state);
    } else {
        headers.emplace_back("anthropic-version: 2023-06-01");
        headers.emplace_back("anthropic-beta: claude-code-20250219,oauth-2025-04-20");
        headers.push_back(
            concat({"User-Agent: claude-cli/", microcodex::anthropic::protocol_version, " (external, sdk-cli)"}));
        headers.emplace_back("x-app: cli");
        headers.push_back("x-claude-code-session-id: " + session_id_);
        headers.emplace_back();  // Fresh request ID on each attempt.
    }
    return headers;
}

std::expected<void, std::string> Agent::performRequest(const std::string& request_body,
                                                       const std::stop_token stop_token, const std::string_view turn_id,
                                                       const bool emit_events, ModelResponse& received) {
    auto headers = requestHeaders(emit_events);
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
        if (config_.provider == Provider::Anthropic) headers.back() = "x-client-request-id: " + makeUuid();
        StreamState state{
            .provider = config_.provider, .turn_id = std::string(turn_id), .events = emit_events ? events_ : nullptr};
        auto completed = receiveModelStream(request, state);
        // Never replay visible output, even on an in-stream authentication error.
        const bool can_replay = state.response.text.empty() && state.output_items.empty() && !state.completed;
        if (state.unauthorized && !renewed && can_replay) {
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
        if (!completed && completed.error().retryable && attempt < (state.rate_limited ? 6U : 3U) && can_replay) {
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
