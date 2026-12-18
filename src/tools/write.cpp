// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#include "tools/write.h"

#include <expected>
#include <string>
#include <string_view>

#include "support/io.h"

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

}  // namespace microcodex
