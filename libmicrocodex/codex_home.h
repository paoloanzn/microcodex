// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <filesystem>
#include <string_view>

#include "libmicrocodex/files_and_output.h"

namespace microcodex {

// Where Codex and MicroCodex keep the login, conversations, skills and hooks:
// CODEX_HOME, or ~/.codex. Empty when HOME is not set either.
inline std::filesystem::path codexHomeDirectory() {
    if (const std::string_view codex_home = io::environmentValue("CODEX_HOME"); !codex_home.empty()) return codex_home;
    const std::string_view home = io::environmentValue("HOME");
    return home.empty() ? std::filesystem::path{} : std::filesystem::path(home) / ".codex";
}

}  // namespace microcodex
