// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#include "libmicrocodex/tools/write.h"

#include <array>
#include <expected>
#include <string>
#include <string_view>

#include "libmicrocodex/files_and_output.h"
#include "libmicrocodex/join_and_trim.h"
#include "libmicrocodex/size_optimization.h"
#include "libmicrocodex/tools/argument_schema.h"

MICROCODEX_SIZE_BEGIN

namespace microcodex {

std::expected<void, std::string> write(const std::string& path, const std::string_view content) {
    if (io::canOpen(path)) return std::unexpected("Overwriting an existing file is not allowed");
    return io::writeFile(path, content);
}

namespace builtin {
namespace {

constexpr std::array write_parameters{text("path"), text("content")};

std::expected<std::string, std::string> createFile(const std::string& path, const std::string_view content) {
    TRY_VOID(write(path, content));
    return "Created " + path;
}

}  // namespace

constexpr Definition write_tool{
    .description = "Create a new file with content. Fails when the path already exists.",
    .parameters = schema<write_parameters>,
    .execute = execute<createFile, write_parameters>,
};

}  // namespace builtin

}  // namespace microcodex

MICROCODEX_SIZE_END
