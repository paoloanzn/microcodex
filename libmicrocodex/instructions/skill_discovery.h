// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace microcodex {

struct SkillMetadata {
    std::string name;
    std::string description;
    // Absolute and without links, so that a skill has one path.
    std::string path;
    // What the user writes to call it: "$name", or "[$name](path)" when the
    // name alone would not find it. Empty when a mention cannot hold the name.
    std::string mention;
    // False when `allow_implicit_invocation: false` in agents/openai.yaml leaves
    // it to the user to call the skill.
    bool in_catalog = true;
};

// Recursively discovers SKILL.md files and reads only their YAML-frontmatter
// name and description. Invalid or unreadable skills are omitted. The folders
// are Codex's: $CODEX_HOME/skills, ~/.agents/skills, /etc/codex/skills, and
// .agents/skills and .codex/skills in each directory from the root of the git
// repository down to the working directory.
std::vector<SkillMetadata> discoverCodexSkills();

// Returns the developer-instruction catalog consumed by the base prompt,
// or an empty string when it has no skills.
std::string availableSkillsInstructions(std::span<const SkillMetadata> skills);

// The skills that a message of the user calls, by the rules of Codex: `$name`
// anywhere in it, unless two skills have that name or it is a common
// environment variable such as $HOME, and `[$name](path)`.
std::vector<const SkillMetadata*> mentionedSkills(std::string_view message, std::span<const SkillMetadata> skills);

// The message that gives the model the whole SKILL.md, or nothing when the file
// cannot be read.
std::optional<std::string> skillMessage(const SkillMetadata& skill);

// The skills whose name has the letters of `typed`, which follows a '$', in the
// same order, best first. None for what is rather a shell variable.
std::vector<const SkillMetadata*> matchingSkills(std::string_view typed, std::span<const SkillMetadata> skills);

}  // namespace microcodex
