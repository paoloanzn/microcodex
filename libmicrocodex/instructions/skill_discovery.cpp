// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#include "libmicrocodex/instructions/skill_discovery.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "libmicrocodex/codex_home.h"
#include "libmicrocodex/conversations/workspace_snapshot.h"
#include "libmicrocodex/files_and_output.h"
#include "libmicrocodex/join_and_trim.h"
#include "libmicrocodex/size_optimization.h"

MICROCODEX_SIZE_BEGIN

namespace microcodex {

namespace {

constexpr std::size_t maximum_skill_file_bytes = std::size_t{1024} * 1024;
constexpr std::size_t maximum_skill_entries = 20'000;
constexpr std::size_t maximum_scan_depth = 6;

std::string yamlScalar(std::string_view value) {
    value = trim(value);
    if (value.size() >= 2 &&
        ((value.front() == '"' && value.back() == '"') || (value.front() == '\'' && value.back() == '\''))) {
        const char quote = value.front();
        value.remove_prefix(1);
        value.remove_suffix(1);
        std::string decoded;
        decoded.reserve(value.size());
        for (std::size_t index = 0; index < value.size(); ++index) {
            if (quote == '\'' && value[index] == '\'' && index + 1 < value.size() && value[index + 1] == '\'') {
                decoded += '\'';
                ++index;
            } else if (quote == '"' && value[index] == '\\' && index + 1 < value.size()) {
                const char escaped = value[++index];
                if (escaped == 'n')
                    decoded += '\n';
                else if (escaped == 't')
                    decoded += '\t';
                else
                    decoded += escaped;
            } else {
                decoded += value[index];
            }
        }
        return decoded;
    }
    return std::string(value);
}

struct FrontMatter {
    std::string name;
    std::string description;
    bool closed = false;
};

// The front matter field a key sets, or null for keys skills do not use.
std::string* frontMatterField(FrontMatter& front_matter, const std::string_view key) {
    if (key == "name") return &front_matter.name;
    if (key == "description") return &front_matter.description;
    return nullptr;
}

// Read the name and description from the YAML front matter that follows the
// opening "---" line, up to the closing "---". Folded and literal block
// scalars (">", ">-", "|", "|-") join their indented lines with spaces.
FrontMatter readFrontMatter(io::LineReader& input) {
    FrontMatter front_matter;
    std::string line;
    std::string* folded = nullptr;
    while (input.getline(line)) {
        if (trim(line) == "---") {
            front_matter.closed = true;
            break;
        }

        const bool indented = !line.empty() && isSpace(line.front());
        if (folded != nullptr && indented) {
            const std::string_view continuation = trim(line);
            if (!continuation.empty()) {
                if (!folded->empty()) *folded += ' ';
                folded->append(continuation);
            }
            continue;
        }
        folded = nullptr;

        const std::size_t colon = line.find(':');
        if (colon == std::string::npos) continue;
        const std::string_view key = trim(std::string_view(line).substr(0, colon));
        const std::string_view value = trim(std::string_view(line).substr(colon + 1));
        std::string* target = frontMatterField(front_matter, key);
        if (target == nullptr) continue;

        if (value == ">" || value == ">-" || value == "|" || value == "|-") {
            target->clear();
            folded = target;
        } else {
            *target = yamlScalar(value);
        }
    }
    return front_matter;
}

bool isValidFrontMatter(const FrontMatter& front_matter) {
    const std::string& name = front_matter.name;
    const std::string& description = front_matter.description;
    return front_matter.closed && !name.empty() && !description.empty() && name.size() <= 128 &&
           description.size() <= 1024 && name.find_first_of("\r\n") == std::string::npos &&
           description.find_first_of("\r\n") == std::string::npos;
}

// Whether the skill's agents/openai.yaml lets the model use it unasked.
bool allowsImplicitUse(const std::string_view skill_path) {
    io::LineReader input(concat({skill_path.substr(0, skill_path.rfind('/')), "/agents/openai.yaml"}));
    if (!input) return true;
    std::string line;
    while (input.getline(line)) {
        constexpr std::string_view key = "allow_implicit_invocation:";
        const std::string_view text = trim(std::string_view(line).substr(0, line.find('#')));
        if (text.starts_with(key)) return trim(text.substr(key.size())) != "false";
    }
    return true;
}

std::optional<SkillMetadata> readSkillMetadata(const std::string& path) {
    const std::optional<std::uint64_t> size = io::fileSize(path);
    if (!size || *size > maximum_skill_file_bytes) return std::nullopt;

    io::LineReader input(path);
    if (!input) return std::nullopt;

    std::string line;
    if (!input.getline(line) || trim(line) != "---") return std::nullopt;

    FrontMatter front_matter = readFrontMatter(input);
    if (!isValidFrontMatter(front_matter)) {
        return std::nullopt;
    }

    std::string absolute = io::canonicalPath(path);
    if (absolute.empty()) return std::nullopt;
    const bool in_catalog = allowsImplicitUse(absolute);
    return SkillMetadata{.name = std::move(front_matter.name),
                         .description = std::move(front_matter.description),
                         .path = std::move(absolute),
                         .mention = {},
                         .in_catalog = in_catalog};
}

// Adds the skills below `root`.
void readSkills(const std::string& root, std::vector<SkillMetadata>& skills) {
    if (!io::isDirectory(root)) return;

    // A directory being read, below the one before it. Links to directories
    // are followed, so the depth limit also ends a circle of links.
    struct Level {
        std::string path;
        io::DirectoryReader names;
    };
    std::vector<Level> levels;
    levels.push_back({.path = root, .names = io::DirectoryReader(root)});
    for (std::size_t entries = 0; !levels.empty() && entries < maximum_skill_entries;) {
        const std::string_view name = levels.back().names.next();
        if (name.empty()) {
            levels.pop_back();
            continue;
        }
        ++entries;
        std::string path = io::join(levels.back().path, name);
        if (io::isDirectory(path)) {
            if (levels.size() > maximum_scan_depth) continue;
            io::DirectoryReader names(path);
            levels.push_back({.path = std::move(path), .names = std::move(names)});
        } else if (name == "SKILL.md" && io::isRegularFile(path)) {
            auto skill = readSkillMetadata(path);
            // Links can lead to one skill from two folders.
            if (skill && !std::ranges::contains(skills, skill->path, &SkillMetadata::path)) {
                skills.push_back(std::move(*skill));
            }
        }
    }
}

constexpr bool isMentionCharacter(const char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-' ||
           c == ':';
}

// The name that follows a '$' at the start of `text`, or an empty view.
std::string_view mentionedName(const std::string_view text) {
    if (!text.starts_with('$')) return {};
    const std::string_view name = text.substr(1);
    return name.substr(0, static_cast<std::size_t>(std::ranges::find_if_not(name, isMentionCharacter) - name.begin()));
}

// Names that a `$` usually makes a variable. Codex has the same list.
bool isCommonVariable(const std::string_view name) {
    constexpr std::array<std::string_view, 11> variables{
        "PATH", "HOME", "USER", "SHELL", "PWD", "TMPDIR", "TEMP", "TMP", "LANG", "TERM", "XDG_CONFIG_HOME"};
    return std::ranges::any_of(variables, [name](const auto variable) { return equalsIgnoringCase(name, variable); });
}

// What finds the skill at `index`, once all of them are known.
std::string mentionOf(const std::span<const SkillMetadata> skills, const std::size_t index) {
    const std::string& name = skills[index].name;
    if (!std::ranges::all_of(name, isMentionCharacter)) return {};
    if (!isCommonVariable(name) && std::ranges::count(skills, name, &SkillMetadata::name) == 1) return "$" + name;
    return concat({"[$", name, "](", skills[index].path, ")"});
}

// How well a name matches what was typed, as in Codex: less is better, and
// nothing is no match. Letters close together and a match at the start count.
std::optional<int> matchScore(const std::string_view name, const std::string_view typed) {
    std::size_t first = 0;
    std::size_t end = 0;
    for (const char wanted : typed) {
        while (end < name.size() && lowercase(name[end]) != lowercase(wanted)) ++end;
        if (end == name.size()) return std::nullopt;
        if (&wanted == typed.data()) first = end;
        ++end;
    }
    return static_cast<int>(end - first - typed.size()) - (first == 0 ? 100 : 0);
}

}  // namespace

std::vector<SkillMetadata> discoverCodexSkills() {
    std::vector<SkillMetadata> skills;
    const std::string home = codexHomeDirectory();
    if (!home.empty()) readSkills(io::join(home, "skills"), skills);
    const std::string_view user_home = io::environmentValue("HOME");
    if (!user_home.empty()) readSkills(io::join(user_home, ".agents/skills"), skills);
    readSkills("/etc/codex/skills", skills);
    // Outside a repository only the working directory counts.
    std::string directory;
    for (std::size_t parents = gitRootDepth().value_or(0);; --parents) {
        readSkills(directory + ".agents/skills", skills);
        readSkills(directory + ".codex/skills", skills);
        if (parents == 0) break;
        directory += "../";
    }

    // A path occurs once, so (name, path) fully determines the
    // order. Heap sort keeps the O(n log n) bound without instantiating
    // introsort's partition and insertion paths for a large owning record.
    const auto by_name = [](const SkillMetadata& left, const SkillMetadata& right) {
        if (left.name != right.name) return left.name < right.name;
        return left.path < right.path;
    };
    std::ranges::make_heap(skills, by_name);
    std::ranges::sort_heap(skills, by_name);
    for (std::size_t index = 0; index < skills.size(); ++index) skills[index].mention = mentionOf(skills, index);
    return skills;
}

std::string availableSkillsInstructions(const std::span<const SkillMetadata> skills) {
    if (std::ranges::none_of(skills, &SkillMetadata::in_catalog)) return {};

    std::string catalog =
        "\n\n## Skills\n"
        "A skill is a set of local instructions stored in a `SKILL.md` file. "
        "Below are the skills available in this session. Each entry includes a name, "
        "description, and absolute file path.\n\n"
        "### Available skills\n";
    for (const SkillMetadata& skill : skills) {
        if (!skill.in_catalog) continue;
        catalog += concat({"- ", skill.name, ": ", skill.description, " (file: ", skill.path, ")\n"});
    }
    return catalog;
}

std::vector<const SkillMetadata*> mentionedSkills(std::string_view message,
                                                  const std::span<const SkillMetadata> skills) {
    std::vector<const SkillMetadata*> mentioned;
    if (skills.empty()) return mentioned;
    const auto add = [&](const SkillMetadata& skill) {
        if (!std::ranges::contains(mentioned, &skill)) mentioned.push_back(&skill);
    };
    while (!message.empty()) {
        // "[$name](path)" names one file, whatever else has that name.
        if (const std::string_view name = mentionedName(message.substr(1)); message.front() == '[' && !name.empty()) {
            const std::string_view after = message.substr(name.size() + 2);
            const std::string_view link =
                trimStart(after.substr(std::min<std::size_t>(after.size(), 1)), all_whitespace);
            const std::size_t end = link.find(')');
            if (after.starts_with(']') && link.starts_with('(') && end != std::string_view::npos) {
                std::string_view path = trim(link.substr(1, end - 1));
                constexpr std::string_view scheme = "skill://";
                if (path.starts_with(scheme)) path.remove_prefix(scheme.size());
                const auto skill = std::ranges::find(skills, path, &SkillMetadata::path);
                if (skill != skills.end()) add(*skill);
                message = link.substr(end + 1);
                continue;
            }
        }
        const std::string_view name = mentionedName(message);
        if (!name.empty()) {
            // A name that finds more than one skill has another mention.
            const auto skill = std::ranges::find_if(skills, [name](const SkillMetadata& known) {
                return known.name == name && known.mention.starts_with('$');
            });
            if (skill != skills.end()) add(*skill);
        }
        message.remove_prefix(name.size() + 1);
    }
    return mentioned;
}

std::optional<std::string> skillMessage(const SkillMetadata& skill) {
    const std::optional<std::string> text = io::readAt(skill.path, 0, maximum_skill_file_bytes);
    if (!text) return std::nullopt;
    return concat({"<skill>\n<name>", skill.name, "</name>\n<path>", skill.path, "</path>\n", *text, "\n</skill>"});
}

std::vector<const SkillMetadata*> matchingSkills(const std::string_view typed,
                                                 const std::span<const SkillMetadata> skills) {
    const bool variable =
        isCommonVariable(typed) && std::ranges::none_of(typed, [](const char c) { return c >= 'a' && c <= 'z'; });
    // $1 and $- are the shell's too.
    if (variable || (!typed.empty() && typed.find_first_not_of("0123456789-_") == std::string_view::npos)) return {};
    std::vector<std::pair<int, const SkillMetadata*>> matches;
    for (const SkillMetadata& skill : skills) {
        const std::optional<int> score = matchScore(skill.name, typed);
        if (score && !skill.mention.empty()) matches.emplace_back(*score, &skill);
    }
    // The skills are in one array sorted by name, so equal scores stay that way.
    std::ranges::make_heap(matches);
    std::ranges::sort_heap(matches);
    std::vector<const SkillMetadata*> found;
    found.reserve(matches.size());
    for (const auto& [score, skill] : matches) found.push_back(skill);
    return found;
}

}  // namespace microcodex

MICROCODEX_SIZE_END
