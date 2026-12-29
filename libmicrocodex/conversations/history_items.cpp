// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#include "libmicrocodex/conversations/history_items.h"

#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include "libmicrocodex/command_execution/child_process.h"
#include "libmicrocodex/error_return.h"
#include "libmicrocodex/files_and_output.h"
#include "libmicrocodex/join_and_trim.h"
#include "libmicrocodex/json.h"
#include "libmicrocodex/size_optimization.h"
#include "libmicrocodex/text_encoding.h"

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

// Every request repeats the images, so one with more bytes than this is shrunk
// to 2048 pixels a side, as Codex does, when the system has a program for it.
constexpr std::size_t large_image_bytes = std::size_t{1} << 20U;
constexpr std::size_t maximum_image_bytes = std::size_t{16} << 20U;
#ifdef __APPLE__
constexpr const char* shrink_command =
    R"(d=$(mktemp -d) && sips -Z 2048 -s format jpeg "$0" --out "$d/i" >&2 && cat "$d/i"; rm -r "$d")";
#else
constexpr const char* shrink_command =
    R"($(command -v magick || command -v convert) '-[0]' -resize '2048x2048>' -background white -flatten jpeg:- <"$0")";
#endif

// How imagePart() starts. Its end is the first `"}`, which Base64 cannot have,
// and text in an item cannot look like it, because its quotes are escaped.
constexpr std::string_view image_start = R"({"type":"input_image","detail":"high","image_url":")";

// Where an item's first image from `position` on starts, and its length.
std::pair<std::size_t, std::size_t> findImage(const std::string_view item, const std::size_t position) {
    const std::size_t start = item.find(image_start, position);
    return {start, start == std::string_view::npos ? 0 : item.find("\"}", start) + 2 - start};
}

struct ImageTag {
    std::size_t start = std::string_view::npos;
    std::size_t open_end = 0;  // where the image belongs
    std::size_t end = 0;
    std::string_view label;
    std::string_view path;
};

// The first image tag of a message from `position` on.
std::optional<ImageTag> findImageTag(const std::string_view message, const std::size_t position) {
    constexpr std::string_view open = "<image name=[Image #";
    constexpr std::string_view middle = "] path=\"";
    constexpr std::string_view close = "</image>";
    const std::size_t start = message.find(open, position);
    const std::size_t label_end = message.find(middle, start);
    const std::size_t path_end = message.find("\">", label_end);
    if (path_end == std::string_view::npos) return std::nullopt;
    const std::size_t label = start + open.find('[');
    const std::size_t path = label_end + middle.size();
    const std::size_t open_end = path_end + 2;
    return ImageTag{.start = start,
                    .open_end = open_end,
                    .end = open_end + (message.substr(open_end).starts_with(close) ? close.size() : 0),
                    .label = message.substr(label, label_end + 1 - label),
                    .path = message.substr(path, path_end - path)};
}

std::string textPart(const std::string_view text) { return json::object(R"({"type":"input_text","text":$})", text); }

bool removeImages(const std::span<std::string> items) {
    bool removed = false;
    for (std::string& item : items) {
        for (auto [start, length] = findImage(item, 0); length != 0; std::tie(start, length) = findImage(item, start)) {
            item.replace(start, length, textPart("[The server refused this image]"));
            removed = true;
        }
    }
    return removed;
}

}  // namespace

std::expected<std::string, std::string> imageTag(const std::string& path, const std::size_t number) {
    if (!io::isRegularFile(path) || imageType(io::readAt(path, 0, 12).value_or("")).empty()) {
        return std::unexpected(concat({"Not a PNG, JPEG, GIF or WebP file: ", path}));
    }
    // Absolute, as a resumed conversation can have another working directory.
    return concat({"<image name=[Image #", std::to_string(number), "] path=\"",
                   path.starts_with('/') ? path : io::join(io::currentDirectory(), path), "\"></image>"});
}

std::string shortenImageTags(std::string message, std::vector<std::pair<std::string, std::string>>* tags) {
    std::size_t position = 0;
    while (const auto tag = findImageTag(message, position)) {
        const std::string label(tag->label);
        const std::size_t length = tag->end - tag->start;
        if (tags != nullptr) tags->emplace_back(label, message.substr(tag->start, length));
        message.replace(tag->start, length, label);
        position = tag->start + label.size();
    }
    return message;
}

std::string_view imageType(const std::string_view bytes) {
    if (bytes.starts_with("\x89PNG\r\n\x1a\n")) return "png";
    if (bytes.starts_with("\xff\xd8\xff")) return "jpeg";
    if (bytes.starts_with("GIF87a") || bytes.starts_with("GIF89a")) return "gif";
    if (bytes.starts_with("RIFF") && bytes.size() >= 12 && bytes.substr(8, 4) == "WEBP") return "webp";
    return {};
}

std::expected<std::string, std::string> imagePart(const std::string& path) {
    const std::uint64_t size = io::fileSize(path).value_or(0);
    std::string bytes;
    if (size > large_image_bytes) {
        auto shrunk = runProgram({"/bin/sh", "-c", shrink_command, path}, {}, {}, 30);
        if (shrunk) bytes = std::move(shrunk->output);
    }
    if (imageType(bytes).empty()) {
        if (size > maximum_image_bytes) return std::unexpected("The image is larger than 16 MiB");
        bytes = io::readAll(path).value_or("");
    }
    const std::string_view type = imageType(bytes);
    if (type.empty()) return std::unexpected("Could not read the image");
    return concat({image_start, "data:image/", type, ";base64,", base64Encode(bytes, base64), "\"}"});
}

bool removeRefusedImages(const std::string_view error, const std::span<std::string> items,
                         const std::size_t turn_start) {
    // A damaged image, a model that takes none, or too many of them. An
    // earlier turn's image is only to blame when this one has none.
    const bool refused = error.starts_with("Codex API returned HTTP 413") ||
                         (error.starts_with("Codex API returned HTTP 400") && error.contains("image"));
    return refused && (removeImages(items.subspan(turn_start)) || removeImages(items));
}

std::size_t contextBytes(const std::string_view item) {
    // About 3,000 tokens, the most that an image costs with "detail":"high".
    constexpr std::size_t image_bytes = 9000;
    std::size_t bytes = item.size();
    for (auto [start, length] = findImage(item, 0); length != 0;
         std::tie(start, length) = findImage(item, start + length)) {
        bytes = bytes - length + image_bytes;
    }
    // Base64 has four bytes for every three.
    const std::string type = responseItemType(item).value_or("");
    if (type == "reasoning" || type == "compaction") {
        bytes -= json::valueAt(item, {"encrypted_content"}).value_or("").size() / 4;
    }
    return bytes;
}

std::string promptItem(const std::string_view message) {
    std::string content;
    std::size_t position = 0;
    while (const auto tag = findImageTag(message, position)) {
        content += textPart(message.substr(position, tag->open_end - position)) + ',';
        const auto image = imagePart(std::string(tag->path));
        content += (image ? *image : textPart(concat({"[", image.error(), "]"}))) + ',';
        position = tag->open_end;
    }
    if (content.empty()) return userMessageItem(message);
    return concat(
        {R"({"type":"message","role":"user","content":[)", content, textPart(message.substr(position)), "]}"});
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

std::string toolOutputItem(const CodexToolOutput& output) {
    if (!output.image.empty()) {
        return json::object(R"({"type":"function_call_output","call_id":$,"output":[$,$]})", output.call_id,
                            json::Raw{textPart(output.output)}, json::Raw{output.image});
    }
    return json::object(R"({"type":"function_call_output","call_id":$,"output":$})", output.call_id, output.output);
}

void answerSkippedCalls(std::vector<std::string>& items) {
    if (items.empty()) return;
    const auto marker = responseMessage(items.back()).value_or(std::nullopt);
    if (!marker || marker->role != "user" || !marker->text.starts_with("<turn_aborted>\n")) return;

    // A batch of calls gets all its outputs at once, so only calls after the
    // last output can lack one.
    std::vector<std::string> outputs;
    for (std::size_t index = items.size() - 1; index > 0; --index) {
        const std::string& item = items[index - 1];
        if (responseItemType(item) == "function_call_output") break;
        auto call = responseToolCall(item).value_or(std::nullopt);
        if (!call) continue;
        outputs.push_back(toolOutputItem({.call_id = std::move(call->call_id),
                                          .output = "Error: The turn was interrupted before this tool call ran"}));
    }
    items.insert(items.end() - 1, outputs.rbegin(), outputs.rend());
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
    const std::string_view value = reader.value("output");
    CodexToolOutput output{.call_id = reader.string("call_id")};
    // An output with an image is a list, like the content of a message.
    auto text = value.starts_with('[') ? joinedText(value) : json::string(value);
    reader.require(text.has_value(), "Invalid output");
    output.output = std::move(text).value_or("");
    if (reader.failed()) return std::unexpected("Invalid function_call_output response item");
    return output;
}

}  // namespace microcodex

MICROCODEX_SIZE_END
