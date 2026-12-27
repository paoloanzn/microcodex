// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#include "libmicrocodex/instructions/agents_md.h"

#include <cstddef>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

#include "libmicrocodex/codex_home.h"
#include "libmicrocodex/files_and_output.h"
#include "libmicrocodex/join_and_trim.h"
#include "libmicrocodex/size_optimization.h"

MICROCODEX_SIZE_BEGIN

namespace microcodex {

namespace {

constexpr std::size_t maximum_instructions_bytes = std::size_t{32} * 1024;

// Adds the instructions in `directory` to `all`, after `heading` and the
// directory's name when there is a heading.
void addInstructions(std::string& all, const std::string& directory, const std::string_view heading) {
    for (const char* name : {"AGENTS.override.md", "AGENTS.md"}) {
        const std::string path = concat({directory, "/", name});
        std::error_code error;
        if (!std::filesystem::is_regular_file(path, error)) continue;

        std::optional<std::string> read = io::readAt(path, 0, maximum_instructions_bytes + 1);
        if (!read) continue;
        std::string text = std::move(*read);

        const bool cut = text.size() > maximum_instructions_bytes;
        if (cut) {
            // Cut before a UTF-8 continuation byte so no character is split.
            std::size_t end = maximum_instructions_bytes;
            while (end > 0 && (static_cast<unsigned char>(text[end]) & 0xC0U) == 0x80U) --end;
            text.resize(end);
        }
        std::string loaded(trim(text));
        if (loaded.empty()) continue;
        if (cut) {
            // Tell the model what is missing and where to read the rest.
            const auto size = std::filesystem::file_size(path, error);
            loaded += concat({"\n<truncated>Only the first ", std::to_string(text.size()), " of ",
                              error ? "more" : std::to_string(size), " bytes of ", path, " were loaded.</truncated>"});
        }
        if (!heading.empty()) all += concat({all.empty() ? "" : "\n\n", heading, directory, ":\n\n"});
        all += loaded;
        return;
    }
}

}  // namespace

std::string loadInstructions() {
    std::string all;
    const std::string home = codexHomeDirectory().string();
    if (!home.empty()) addInstructions(all, home, {});

    std::error_code error;
    const std::string working_directory = std::filesystem::current_path(error).string();
    // Outside a repository only the working directory counts.
    std::size_t end = working_directory.size();
    for (std::size_t parent = end; parent != std::string::npos; parent = working_directory.rfind('/', parent - 1)) {
        if (io::canOpen(working_directory.substr(0, parent) + "/.git")) {
            end = parent;
            break;
        }
        if (parent == 0) break;
    }
    // From the root of the repository down to the working directory.
    for (;; end = working_directory.find('/', end + 1)) {
        const std::string directory = working_directory.substr(0, end);
        if (directory != home) addInstructions(all, directory, "Instructions for ");
        if (end >= working_directory.size()) return all;
    }
}

}  // namespace microcodex

MICROCODEX_SIZE_END
