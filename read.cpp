// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#include "read.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <stop_token>
#include <string>
#include <utility>

#include "builtin-tool.h"
#include "io.h"
#include "tool.h"

namespace {

size_t bytesToRead(size_t size, size_t offset, size_t limit) { return std::min(limit, size - offset); }

}  // namespace

namespace microcodex {

std::expected<std::string, std::string> read(const std::string& path, size_t offset, size_t limit) {
    const io::File file(path);
    if (!file) {
        return std::unexpected("Could not open file");
    }

    const std::optional<std::uint64_t> file_size = file.size();
    if (!file_size) {
        return std::unexpected("Could not get file size");
    }

    const auto size = static_cast<size_t>(*file_size);
    if (offset > size) {
        return std::unexpected("Offset is beyond file size");
    }

    const size_t length = bytesToRead(size, offset, limit);
    std::optional<std::string> data = file.readAt(offset, length);
    if (!data || data->size() != length) {
        return std::unexpected("Could not read file");
    }

    return std::move(*data);
}

namespace builtin {
namespace {

Result executeRead(const ToolArguments& arguments, const std::stop_token stop_token) {
    auto path = arguments.string("path");
    auto offset = arguments.size("offset");
    auto limit = arguments.size("limit");
    if (!path) return std::unexpected(path.error());
    if (!offset) return std::unexpected(offset.error());
    if (!limit) return std::unexpected(limit.error());
    if (stop_token.stop_requested()) {
        return std::unexpected("Tool execution interrupted");
    }
    auto result = read(*path, *offset, *limit);
    if (!result) return std::unexpected(result.error());
    return ToolResult{.output = std::move(*result), .edit = {}};
}

}  // namespace

constexpr Definition read_tool{
    .description = "Read up to limit bytes from a file starting at offset.",
    .parameters =
        R"({"type":"object","properties":{"path":{"type":"string"},"offset":{"type":"integer","minimum":0},"limit":{"type":"integer","minimum":0}},"required":["path","offset","limit"],"additionalProperties":false})",
    .execute = executeRead,
};

}  // namespace builtin

}  // namespace microcodex
