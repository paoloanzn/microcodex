// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#include "libmicrocodex/tools/read.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <utility>

#include "libmicrocodex/files_and_output.h"
#include "libmicrocodex/size_optimization.h"
#include "libmicrocodex/tools/argument_schema.h"

MICROCODEX_SIZE_BEGIN

namespace microcodex {

namespace {

size_t bytesToRead(size_t size, size_t offset, size_t limit) { return std::min(limit, size - offset); }

}  // namespace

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

constexpr std::array read_parameters{text("path"), count("offset"), count("limit")};

}  // namespace

constexpr Definition read_tool{
    .description = "Read up to limit bytes from a file starting at offset.",
    .parameters = schema<read_parameters>,
    .execute = execute<read, read_parameters>,
};

}  // namespace builtin

}  // namespace microcodex

MICROCODEX_SIZE_END
