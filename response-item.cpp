// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#include "response-item.h"

#include <expected>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>

#include "concat.h"
#include "json.h"
#include "model-catalog.h"
#include "size-policy.h"

MICROCODEX_SIZE_BEGIN

namespace microcodex {

namespace {

// The text of a message: its text parts joined.
std::expected<std::string, std::string> joinedText(const std::string_view content) {
    TRY(parts, json::jsonArrayElements(content));
    std::string text;
    for (const std::string_view part : parts) {
        json::Reader reader(part);
        const std::string type = reader.string("type");
        if (type == "input_text" || type == "output_text") appendText(text, reader.string("text"));
        if (reader.failed()) return reader.error();
    }
    return text;
}

std::expected<void, std::string> appendToolResult(std::string& body, const std::string_view item) {
    json::Reader output(item);
    const auto id = output.value("call_id");
    const auto text = output.value("output");
    const bool failed = output.optionalValue("is_error") == "true";
    if (output.failed()) return output.error();
    json::append(body, R"({"type":"tool_result","tool_use_id":$,"content":$)", json::Raw{id}, json::Raw{text});
    body += failed ? R"(,"is_error":true})" : "}";
    return {};
}

}  // namespace

std::string_view anthropic::toolName(const std::string_view name, const bool outgoing) {
    using Names = std::pair<std::string_view, std::string_view>;
    for (const auto& [local, wire] : {Names{"read", "Read"}, Names{"write", "Write"}, Names{"edit", "Edit"},
                                      Names{"bash", "Bash"}, Names{"glob", "Glob"}}) {
        if (name == (outgoing ? local : wire)) return outgoing ? wire : local;
    }
    return name;
}

// Adjacent blocks of one role belong in a single message: in particular all
// tool results must lead the user message immediately following a tool batch.
std::expected<void, std::string> anthropic::appendMessages(std::string& body, const std::string_view leading,
                                                           const std::span<const std::string> items,
                                                           const std::string_view final_item) {
    body += R"(,"messages":[)";
    std::string_view previous;
    const auto start = [&](const std::string_view role) {
        if (previous == role) {
            body += ',';
            return;
        }
        if (!previous.empty()) body += "]},";
        json::append(body, R"({"role":$,"content":[)", role);
        previous = role;
    };
    const auto append = [&](const std::string_view item) -> std::expected<void, std::string> {
        TRY(type, responseItemType(item));
        if (type == "message") {
            TRY(message, responseMessage(item));
            // Developer hook context and AGENTS.md are input, never assistant output.
            start(message->role == "assistant" ? "assistant" : "user");
            json::append(body, R"({"type":"text","text":$})", message->text);
        } else if (type == "function_call_output") {
            start("user");
            return appendToolResult(body, item);
        } else if (type == "tool_use" || type == "thinking" || type == "redacted_thinking") {
            start("assistant");
            body += item;
        } else {
            return std::unexpected("Unsupported Messages history item");
        }
        return {};
    };
    if (!leading.empty()) TRY_VOID(append(leading));
    for (const auto& item : items) TRY_VOID(append(item));
    if (!final_item.empty()) TRY_VOID(append(final_item));
    body += "]}]";
    return {};
}

std::string userMessageItem(const std::string_view message) {
    return json::object(R"({"type":"message","role":"user","content":[{"type":"input_text","text":$}]})", message);
}

std::string assistantMessageItem(const std::string_view message) {
    return json::object(R"({"type":"message","role":"assistant","content":[{"type":"output_text","text":$}]})",
                        message);
}

std::string summaryItem(const std::string_view summary) {
    return userMessageItem(concat({"<conversation_summary>\n", summary, "\n</conversation_summary>"}));
}

std::string turnAbortedItem(const std::string_view reason) {
    return userMessageItem(concat({"<turn_aborted>\n", reason, "\n</turn_aborted>"}));
}

std::string toolOutputItem(const ToolOutput& output, const Provider provider) {
    // OpenAI replays the record verbatim and doesn't accept is_error.
    if (provider == Provider::Anthropic && output.failed) {
        return json::object(R"({"type":"function_call_output","call_id":$,"output":$,"is_error":true})", output.call_id,
                            output.output);
    }
    return json::object(R"({"type":"function_call_output","call_id":$,"output":$})", output.call_id, output.output);
}

std::expected<std::string, std::string> responseItemType(const std::string_view item) {
    return json::requiredJsonString(item, "type");
}

std::expected<std::optional<ResponseMessage>, std::string> responseMessage(const std::string_view item) {
    TRY(type, responseItemType(item));
    if (type != "message") return std::nullopt;

    json::Reader reader(item);
    std::string role = reader.string("role");
    const std::optional<std::string_view> content = reader.optionalValue("content");
    if (reader.failed()) return reader.error();
    if (!content) return std::unexpected("Response message has no content");
    TRY(text, joinedText(*content));
    return ResponseMessage{.role = std::move(role), .text = std::move(text)};
}

std::expected<std::optional<ToolCall>, std::string> responseToolCall(const std::string_view item) {
    TRY(type, responseItemType(item));
    if (type == "tool_use") {
        json::Reader block(item);
        const auto name = block.string("name");
        ToolCall call{.call_id = block.string("id"),
                      .name = std::string(anthropic::toolName(name, false)),
                      .arguments = std::string(block.value("input"))};
        if (block.failed()) return block.error();
        return call;
    }
    if (type != "function_call") return std::nullopt;

    json::Reader reader(item);
    ToolCall call{
        .call_id = reader.string("call_id"), .name = reader.string("name"), .arguments = reader.string("arguments")};
    if (reader.failed()) return std::unexpected("Invalid function_call response item");
    return call;
}

std::expected<std::optional<ToolOutput>, std::string> responseToolOutput(const std::string_view item) {
    TRY(type, responseItemType(item));
    if (type != "function_call_output") return std::nullopt;

    json::Reader reader(item);
    ToolOutput output{.call_id = reader.string("call_id"),
                      .output = reader.string("output"),
                      .failed = reader.optionalValue("is_error") == "true"};
    if (reader.failed()) return std::unexpected("Invalid function_call_output response item");
    return output;
}

}  // namespace microcodex

MICROCODEX_SIZE_END
