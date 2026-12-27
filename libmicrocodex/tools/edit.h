// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstddef>
#include <expected>
#include <string>
#include <string_view>
#include <vector>

namespace microcodex {

// An edit hunk contains only the changed lines and one unchanged line on
// either side. This is enough for the UI without retaining whole files.
struct EditHunk {
    // The first changed line, in the old and in the new file.
    std::size_t old_start;
    std::size_t new_start;
    // As in a diff: each starts with ' ', '-' or '+'.
    std::vector<std::string> lines;
};

struct EditResult {
    std::string path;
    std::vector<EditHunk> hunks;
};

std::expected<EditResult, std::string> edit(const std::string& path, std::string_view old_content,
                                            std::string_view new_content, bool replace_all);

}  // namespace microcodex
