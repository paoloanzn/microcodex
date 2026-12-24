// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <filesystem>
#include <string>
#include <vector>

#include "model-catalog.h"

namespace microcodex {

struct SkillMetadata {
    std::string name;
    std::string description;
    std::filesystem::path path;
};

// CODEX_HOME or ~/.codex for OpenAI, CLAUDE_CONFIG_DIR or ~/.claude for
// Anthropic. Never fall back to the other provider's configuration.
std::filesystem::path providerHome(Provider provider);

// Recursively discovers SKILL.md files and reads only their YAML-frontmatter
// name and description. Invalid or unreadable skills are omitted.
std::vector<SkillMetadata> discoverSkills(Provider provider);

// Returns the developer-instruction catalog consumed by the base prompt,
// or an empty string when no valid skills are installed.
std::string availableSkillsInstructions(Provider provider);

// The user's instructions: those in the provider home, for every project, then those
// of each directory from the root of the git repository down to the working
// directory, or of the working directory alone outside a repository. A
// directory's are the trimmed text of its AGENTS.override.md, or of its
// AGENTS.md when the override is missing, unreadable or blank. A file over
// 32 KiB is cut, and a <truncated> note with its size and path is appended so
// the model knows the rest exists.
std::string loadInstructions(Provider provider);

}  // namespace microcodex
