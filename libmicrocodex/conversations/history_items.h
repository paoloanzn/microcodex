// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstddef>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace microcodex {

struct CodexToolCall {
    std::string call_id;
    std::string name;
    // The Responses API sends function arguments as JSON encoded in a string.
    std::string arguments;
};

struct CodexToolOutput {
    std::string call_id;
    std::string output;
    // What imagePart() returned, or empty. A saved output is read without it.
    std::string image;
};

struct ResponseMessage {
    std::string role;
    std::string text;
};

// An image attached to a message is a tag in the message's text, the one Codex
// writes: <image name=[Image #1] path="/tmp/a.png"></image>. So a message with
// images can be steered, checked by a hook, saved and edited like any other.
// promptItem() reads the files.
//
// The tag for the image file at `path`, or why it cannot be attached.
std::expected<std::string, std::string> imageTag(const std::string& path, std::size_t number = 1);
// The message as shown to the user, with "[Image #1]" for each tag. Adds each
// of those labels and its tag to `tags`.
std::string shortenImageTags(std::string message, std::vector<std::pair<std::string, std::string>>* tags = nullptr);

// "png" and so on when `bytes` start like an image the model can see, or empty.
std::string_view imageType(std::string_view bytes);
// The part of an item that shows the model an image file. Shrinks a large one.
std::expected<std::string, std::string> imagePart(const std::string& path);
// When a request failed because of an image, replaces the images of the items
// from `turn_start` on with a note, or all of them when there is none. Returns
// whether the request can be made again.
bool removeRefusedImages(std::string_view error, std::span<std::string> items, std::size_t turn_start);
// The size of an item, with what an image costs the model instead of its data,
// and encrypted content without its Base64.
std::size_t contextBytes(std::string_view item);

std::string userMessageItem(std::string_view message);
// The same for a message that can have image tags, with the images.
std::string promptItem(std::string_view message);
std::string assistantMessageItem(std::string_view message);
// The message that stands for compacted turns.
std::string summaryItem(std::string_view summary);
// The message that ends an interrupted turn.
std::string turnAbortedItem(std::string_view reason);
std::string toolOutputItem(const CodexToolOutput& output);
// The stream of an interrupted turn can end after its tool calls arrived and
// before they ran. The API rejects a call without an output, so this adds one
// for each of them before the marker that ends `items`. Other items stay as
// they are.
void answerSkippedCalls(std::vector<std::string>& items);

std::expected<std::string, std::string> responseItemType(std::string_view item);
std::expected<std::optional<ResponseMessage>, std::string> responseMessage(std::string_view item);
std::expected<std::optional<CodexToolCall>, std::string> responseToolCall(std::string_view item);
std::expected<std::optional<CodexToolOutput>, std::string> responseToolOutput(std::string_view item);

}  // namespace microcodex
