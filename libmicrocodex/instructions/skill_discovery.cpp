// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#include "libmicrocodex/instructions/skill_discovery.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "libmicrocodex/codex_home.h"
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

// An absolute path without ".", ".." and doubled slashes. A relative one starts
// in the working directory. Empty when that is not known.
std::string absolutePath(std::string path) {
    if (!path.starts_with('/')) {
        const std::string directory = io::currentDirectory();
        if (directory.empty()) return {};
        path = io::join(directory, path);
    }
    std::string absolute;
    for (std::size_t start = 1, end = 0; start <= path.size(); start = end + 1) {
        end = std::min(path.find('/', start), path.size());
        const std::string_view part = std::string_view(path).substr(start, end - start);
        if (part == "..") {
            absolute.resize(absolute.empty() ? 0 : absolute.rfind('/'));
        } else if (!part.empty() && part != ".") {
            absolute += concat({"/", part});
        }
    }
    return absolute;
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

    std::string absolute = absolutePath(path);
    if (absolute.empty()) return std::nullopt;
    return SkillMetadata{.name = std::move(front_matter.name),
                         .description = std::move(front_matter.description),
                         .path = std::move(absolute)};
}

}  // namespace

std::string codexSkillsDirectory() {
    const std::string home = codexHomeDirectory();
    return home.empty() ? home : io::join(home, "skills");
}

std::vector<SkillMetadata> discoverCodexSkills() {
    const std::string root = codexSkillsDirectory();
    if (root.empty() || !io::isDirectory(root)) return {};

    // A directory being read, below the one before it. Links to directories
    // are followed, so the depth limit also ends a circle of links.
    struct Level {
        std::string path;
        io::DirectoryReader names;
    };
    std::vector<Level> levels;
    levels.push_back({.path = root, .names = io::DirectoryReader(root)});
    std::vector<SkillMetadata> skills;
    for (std::size_t entries = 0; !levels.empty() && entries < maximum_skill_entries;) {
        const std::optional<std::string> name = levels.back().names.next();
        if (!name) {
            levels.pop_back();
            continue;
        }
        ++entries;
        std::string path = io::join(levels.back().path, *name);
        if (io::isDirectory(path)) {
            if (levels.size() > maximum_scan_depth) continue;
            io::DirectoryReader names(path);
            levels.push_back({.path = std::move(path), .names = std::move(names)});
        } else if (*name == "SKILL.md" && io::isRegularFile(path)) {
            if (auto skill = readSkillMetadata(path)) skills.push_back(std::move(*skill));
        }
    }

    // A path occurs once per scan, so (name, path) fully determines the
    // order. Heap sort keeps the O(n log n) bound without instantiating
    // introsort's partition and insertion paths for a large owning record.
    const auto by_name = [](const SkillMetadata& left, const SkillMetadata& right) {
        if (left.name != right.name) return left.name < right.name;
        return left.path < right.path;
    };
    std::ranges::make_heap(skills, by_name);
    std::ranges::sort_heap(skills, by_name);
    return skills;
}

std::string availableSkillsInstructions() {
    const std::vector<SkillMetadata> skills = discoverCodexSkills();
    if (skills.empty()) return {};

    std::string catalog =
        "\n\n## Skills\n"
        "A skill is a set of local instructions stored in a `SKILL.md` file. "
        "Below are the skills available in this session. Each entry includes a name, "
        "description, and absolute file path.\n\n"
        "### Available skills\n";
    for (const SkillMetadata& skill : skills) {
        catalog += concat({"- ", skill.name, ": ", skill.description, " (file: ", skill.path, ")\n"});
    }
    return catalog;
}

}  // namespace microcodex

MICROCODEX_SIZE_END
