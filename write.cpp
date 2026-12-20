// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#include "write.h"

#include <expected>
#include <stop_token>
#include <string>
#include <string_view>

#include "builtin-tool.h"
#include "io.h"
#include "tool.h"

namespace {

bool doesFileExist(const std::string& path) { return microcodex::io::canOpen(path); }

}  // namespace

namespace microcodex {

std::expected<int, std::string> write(const std::string& path, std::string_view content) {
    if (doesFileExist(path)) {
        return std::unexpected("Overwriting an existing file is not allowed");
    }

    const io::WriteStatus written = io::writeAll(path, content);
    if (written == io::WriteStatus::OpenFailed) {
        return std::unexpected("Could not create file");
    }
    if (written == io::WriteStatus::WriteFailed) {
        return std::unexpected("Failed to write to file");
    }

    return 0;
}

namespace builtin {
namespace {

Result executeWrite(const ToolArguments& arguments, const std::stop_token stop_token) {
    auto path = arguments.string("path");
    auto content = arguments.string("content");
    if (!path || !content) {
        return std::unexpected(!path ? path.error() : content.error());
    }
    if (stop_token.stop_requested()) {
        return std::unexpected("Tool execution interrupted");
    }
    auto result = write(*path, *content);
    if (!result) {
        return std::unexpected(result.error());
    }
    return ToolResult{.output = "Created " + *path, .edit = {}};
}

}  // namespace

constexpr Definition write_tool{
    .description = "Create a new file with content. Fails when the path already exists.",
    .parameters =
        R"({"type":"object","properties":{"path":{"type":"string"},"content":{"type":"string"}},"required":["path","content"],"additionalProperties":false})",
    .execute = executeWrite,
};

}  // namespace builtin

}  // namespace microcodex
