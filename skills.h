// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <string>

namespace microcodex {

// Returns the developer-instruction catalog consumed by the base prompt,
// or an empty string when no valid skills are installed.
std::string availableSkillsInstructions();

// The user's instructions for every project: the trimmed text of
// $CODEX_HOME/AGENTS.override.md, or of $CODEX_HOME/AGENTS.md when the
// override is missing, unreadable or blank. Empty when neither has any text.
// A file over 32 KiB is cut, and a <truncated> note with its size and path
// is appended so the model knows the rest exists.
std::string loadGlobalInstructions();

}  // namespace microcodex
