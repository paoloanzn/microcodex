// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#include "libmicrocodex/conversations/history_items.h"

#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include "libmicrocodex/error_return.h"
#include "libmicrocodex/join_and_trim.h"
#include "libmicrocodex/json.h"
#include "libmicrocodex/size_optimization.h"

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
        if (type == "input_text" || type == "output_text") text += reader.string("text");
        if (reader.failed()) return reader.error();
    }
    return text;
}

}  // namespace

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

std::string toolOutputItem(const CodexToolOutput& output) {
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

std::expected<std::optional<CodexToolCall>, std::string> responseToolCall(const std::string_view item) {
    TRY(type, responseItemType(item));
    if (type != "function_call") return std::nullopt;

    json::Reader reader(item);
    CodexToolCall call{
        .call_id = reader.string("call_id"), .name = reader.string("name"), .arguments = reader.string("arguments")};
    if (reader.failed()) return std::unexpected("Invalid function_call response item");
    return call;
}

std::expected<std::optional<CodexToolOutput>, std::string> responseToolOutput(const std::string_view item) {
    TRY(type, responseItemType(item));
    if (type != "function_call_output") return std::nullopt;

    json::Reader reader(item);
    CodexToolOutput output{.call_id = reader.string("call_id"), .output = reader.string("output")};
    if (reader.failed()) return std::unexpected("Invalid function_call_output response item");
    return output;
}

}  // namespace microcodex

MICROCODEX_SIZE_END
