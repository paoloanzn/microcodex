// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#include "workspace-snapshot.h"

#include <unistd.h>

#include <atomic>
#include <cstddef>
#include <expected>
#include <filesystem>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "bash.h"

namespace microcodex {

namespace {

// Set for commands that need no other variable: git then never takes the
// real index's lock just to refresh it.
constexpr std::string_view no_optional_locks = "GIT_OPTIONAL_LOCKS=0";

struct GitWorkTree {
    std::filesystem::path top_level;
    std::filesystem::path git_directory;
};

std::string_view trimNewline(std::string_view text) {
    while (!text.empty() && (text.back() == '\n' || text.back() == '\r')) text.remove_suffix(1);
    return text;
}

// Runs git in `directory` and returns its standard output. A non-zero exit
// is an error that quotes git's first line of standard error.
std::expected<std::string, std::string> git(const std::filesystem::path& directory, std::vector<std::string> arguments,
                                            std::string variable, const std::stop_token stop_token) {
    arguments.insert(arguments.begin(), {"git", "-C", directory.string()});
    auto result = runProgram(arguments, std::move(variable), stop_token);
    if (!result) return std::unexpected(result.error());
    if (result->error_code != 0) {
        const std::string_view errors = trimNewline(result->errors);
        return std::unexpected("git " + arguments[3] + " failed" +
                               (errors.empty() ? "" : ": " + std::string(errors.substr(0, errors.find('\n')))));
    }
    return std::move(result->output);
}

// Whether `directory` or a parent holds a .git directory or file. Checked
// before starting git, so a turn outside a repository runs no process.
bool hasGitEntry(const std::filesystem::path& directory) {
    std::error_code error;
    for (std::filesystem::path path = directory;; path = path.parent_path()) {
        if (std::filesystem::exists(path / ".git", error)) return true;
        if (path == path.parent_path()) return false;
    }
}

// The work tree that contains `directory`, or nothing when there is none or
// git cannot run.
std::expected<std::optional<GitWorkTree>, std::string> findWorkTree(const std::filesystem::path& directory,
                                                                    const std::stop_token stop_token) {
    if (!hasGitEntry(directory)) return std::optional<GitWorkTree>{};
    auto output = git(directory, {"rev-parse", "--is-inside-work-tree", "--show-toplevel", "--absolute-git-dir"},
                      std::string(no_optional_locks), stop_token);
    if (!output) {
        if (stop_token.stop_requested()) return std::unexpected(output.error());
        return std::optional<GitWorkTree>{};
    }
    // One line per option, in the order they were given.
    std::string_view lines = trimNewline(*output);
    std::vector<std::string_view> values;
    while (!lines.empty()) {
        const std::size_t end = lines.find('\n');
        values.push_back(lines.substr(0, end));
        lines = end == std::string_view::npos ? std::string_view{} : lines.substr(end + 1);
    }
    if (values.size() != 3 || values[0] != "true") return std::optional<GitWorkTree>{};
    return std::optional<GitWorkTree>{GitWorkTree{.top_level = values[1], .git_directory = values[2]}};
}

// A private index in the git directory, removed on destruction, so the
// user's staged changes are never touched. It starts as a copy of the real
// index, which lets git rehash only the files whose stat data changed.
class TemporaryIndex {
public:
    explicit TemporaryIndex(const std::filesystem::path& git_directory) {
        static std::atomic<unsigned> counter{0};
        path_ = git_directory /
                ("microcodex-index-" + std::to_string(::getpid()) + "-" + std::to_string(counter.fetch_add(1)));
        std::error_code error;
        std::filesystem::copy_file(git_directory / "index", path_, std::filesystem::copy_options::overwrite_existing,
                                   error);
    }
    TemporaryIndex(const TemporaryIndex&) = delete;
    TemporaryIndex& operator=(const TemporaryIndex&) = delete;
    TemporaryIndex(TemporaryIndex&&) = delete;
    TemporaryIndex& operator=(TemporaryIndex&&) = delete;
    ~TemporaryIndex() {
        std::error_code error;
        std::filesystem::remove(path_, error);
    }

    [[nodiscard]] std::string variable() const { return "GIT_INDEX_FILE=" + path_.string(); }

private:
    std::filesystem::path path_;
};

// Stages the whole work tree into `index` and writes it as a tree.
std::expected<std::string, std::string> writeTree(const GitWorkTree& work_tree, const TemporaryIndex& index,
                                                  const std::stop_token stop_token) {
    auto added = git(work_tree.top_level, {"add", "--all"}, index.variable(), stop_token);
    if (!added) return std::unexpected(added.error());
    auto tree = git(work_tree.top_level, {"write-tree"}, index.variable(), stop_token);
    if (!tree) return std::unexpected(tree.error());
    return std::string(trimNewline(*tree));
}

}  // namespace

std::expected<std::optional<std::string>, std::string> captureWorkspaceSnapshot(const std::filesystem::path& directory,
                                                                                const std::string_view key,
                                                                                const std::stop_token stop_token) {
    auto found = findWorkTree(directory, stop_token);
    if (!found) return std::unexpected(found.error());
    const std::optional<GitWorkTree>& work_tree = *found;
    if (!work_tree) return std::optional<std::string>{};

    std::string tree;
    {
        const TemporaryIndex index(work_tree->git_directory);
        auto written = writeTree(*work_tree, index, stop_token);
        if (!written) return std::unexpected(written.error());
        tree = std::move(*written);
    }
    auto referenced = git(work_tree->top_level, {"update-ref", "refs/microcodex/" + std::string(key), tree},
                          std::string(no_optional_locks), stop_token);
    if (!referenced) return std::unexpected(referenced.error());
    return std::optional<std::string>{std::move(tree)};
}

std::expected<void, std::string> restoreWorkspaceSnapshot(const std::filesystem::path& directory,
                                                          const std::string_view snapshot,
                                                          const std::stop_token stop_token) {
    auto found = findWorkTree(directory, stop_token);
    if (!found) return std::unexpected(found.error());
    const std::optional<GitWorkTree>& work_tree = *found;
    if (!work_tree) {
        return std::unexpected("The working directory is not in a git work tree, so its files cannot be restored");
    }

    // Capture the files as they are now, then move from that tree to the
    // snapshot the way a checkout switches branches: only the differences are
    // written or deleted.
    const TemporaryIndex index(work_tree->git_directory);
    auto current = writeTree(*work_tree, index, stop_token);
    if (!current) return std::unexpected(current.error());
    auto restored = git(work_tree->top_level, {"read-tree", "-m", "-u", *current, std::string(snapshot)},
                        index.variable(), stop_token);
    if (!restored) return std::unexpected(restored.error());
    return {};
}

}  // namespace microcodex
