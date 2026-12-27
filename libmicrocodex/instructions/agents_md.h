// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <string>

namespace microcodex {

// The user's instructions: those in $CODEX_HOME, for every project, then those
// of each directory from the root of the git repository down to the working
// directory, or of the working directory alone outside a repository. A
// directory's are the trimmed text of its AGENTS.override.md, or of its
// AGENTS.md when the override is missing, unreadable or blank. A file over
// 32 KiB is cut, and a <truncated> note with its size and path is appended so
// the model knows the rest exists.
std::string loadInstructions();

}  // namespace microcodex
