// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#include "skills.h"

#include <algorithm>
#include <cstddef>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "concat.h"
#include "io.h"
#include "model-catalog.h"
#include "size-policy.h"

MICROCODEX_SIZE_BEGIN

namespace microcodex {

namespace {

constexpr std::size_t maximum_skill_file_bytes = std::size_t{1024} * 1024;
constexpr std::size_t maximum_skill_entries = 20'000;
constexpr int maximum_scan_depth = 6;
constexpr std::size_t maximum_instructions_bytes = std::size_t{32} * 1024;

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

std::optional<SkillMetadata> readSkillMetadata(const std::filesystem::path& path) {
    std::error_code error;
    const auto size = std::filesystem::file_size(path, error);
    if (error || size > maximum_skill_file_bytes) return std::nullopt;

    io::LineReader input(path.string());
    if (!input) return std::nullopt;

    std::string line;
    if (!input.getline(line) || trim(line) != "---") return std::nullopt;

    FrontMatter front_matter = readFrontMatter(input);
    if (!isValidFrontMatter(front_matter)) {
        return std::nullopt;
    }

    const std::filesystem::path absolute = std::filesystem::absolute(path, error);
    if (error) return std::nullopt;
    return SkillMetadata{.name = std::move(front_matter.name),
                         .description = std::move(front_matter.description),
                         .path = absolute.lexically_normal()};
}

}  // namespace

std::filesystem::path providerHome(const Provider provider) {
    const auto paths = defaults(provider);
    if (const auto configured = io::environmentValue(paths.home_variable); !configured.empty()) return configured;
    const std::string_view home = io::environmentValue("HOME");
    return home.empty() ? std::filesystem::path{} : std::filesystem::path(home) / paths.home_folder;
}

std::vector<SkillMetadata> discoverSkills(const Provider provider) {
    const auto home = providerHome(provider);
    if (home.empty()) return {};
    const auto root = home / "skills";
    std::error_code error;
    if (root.empty() || !std::filesystem::is_directory(root, error) || error) return {};

    std::vector<SkillMetadata> skills;
    std::size_t entries = 0;
    const auto options = std::filesystem::directory_options::follow_directory_symlink |
                         std::filesystem::directory_options::skip_permission_denied;
    std::filesystem::recursive_directory_iterator iterator(root, options, error);
    const std::filesystem::recursive_directory_iterator end;
    while (!error && iterator != end && entries < maximum_skill_entries) {
        ++entries;
        const auto& entry = *iterator;
        if (iterator.depth() >= maximum_scan_depth && entry.is_directory(error)) {
            iterator.disable_recursion_pending();
        }
        if (!error && entry.is_regular_file(error) && entry.path().filename() == "SKILL.md") {
            if (auto skill = readSkillMetadata(entry.path())) skills.push_back(std::move(*skill));
        }
        error.clear();
        iterator.increment(error);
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

std::string availableSkillsInstructions(const Provider provider) {
    const std::vector<SkillMetadata> skills = discoverSkills(provider);
    if (skills.empty()) return {};

    std::string catalog =
        "\n\n## Skills\n"
        "A skill is a set of local instructions stored in a `SKILL.md` file. "
        "Below are the skills available in this session. Each entry includes a name, "
        "description, and absolute file path.\n\n"
        "### Available skills\n";
    for (const SkillMetadata& skill : skills) {
        catalog += concat({"- ", skill.name, ": ", skill.description, " (file: ", skill.path.native(), ")\n"});
    }
    return catalog;
}

namespace {

// Cut before a UTF-8 continuation byte so no character is split.
bool truncateInstructions(std::string& text) {
    if (text.size() <= maximum_instructions_bytes) return false;
    std::size_t end = maximum_instructions_bytes;
    while (end > 0 && (static_cast<unsigned char>(text[end]) & 0xC0U) == 0x80U) --end;
    text.resize(end);
    return true;
}

// Adds the instructions in `directory` to `all`, after `heading` and the
// directory's name when there is a heading.
void addInstructions(std::string& all, const std::string& directory, const std::string_view heading,
                     const Provider provider) {
    // Claude's own instructions take priority when present. Shared projects
    // can still supply AGENTS.md to both providers.
    for (const char* name : {"CLAUDE.md", "AGENTS.override.md", "AGENTS.md"}) {
        if (provider == Provider::OpenAI && std::string_view(name) == "CLAUDE.md") continue;
        const std::string path = concat({directory, "/", name});
        std::error_code error;
        if (!std::filesystem::is_regular_file(path, error)) continue;

        std::optional<std::string> read = io::readAt(path, 0, maximum_instructions_bytes + 1);
        if (!read) continue;
        std::string text = std::move(*read);

        const bool cut = truncateInstructions(text);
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

std::string loadInstructions(const Provider provider) {
    std::string all;
    const auto home = providerHome(provider).string();
    if (!home.empty()) addInstructions(all, home, {}, provider);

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
        if (directory != home) addInstructions(all, directory, "Instructions for ", provider);
        if (end >= working_directory.size()) return all;
    }
}

}  // namespace microcodex

MICROCODEX_SIZE_END
