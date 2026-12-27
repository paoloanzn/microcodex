// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#include "libmicrocodex/conversations/workspace_snapshot.h"

#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <expected>
#include <initializer_list>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "libmicrocodex/command_execution/child_process.h"
#include "libmicrocodex/error_return.h"
#include "libmicrocodex/files_and_output.h"
#include "libmicrocodex/join_and_trim.h"
#include "libmicrocodex/size_optimization.h"

MICROCODEX_SIZE_BEGIN

namespace microcodex {

namespace {

// Set for commands that need no other variable: git then never takes the
// real index's lock just to refresh it.
constexpr std::string_view no_optional_locks = "GIT_OPTIONAL_LOCKS=0";

// Runs git in the working directory and returns its standard output. A
// non-zero exit is an error: git's first line of standard error, which names
// the problem, such as "error: Entry 'notes.txt' not uptodate. Cannot merge.".
// Every command used here works on the whole work tree from any directory
// in it.
std::expected<std::string, std::string> git(const std::initializer_list<std::string_view> arguments,
                                            std::string variable, const std::stop_token stop_token) {
    std::vector<std::string> command{"git"};
    for (const std::string_view argument : arguments) command.emplace_back(argument);
    TRY(result, runProgram(command, stop_token, {&variable, 1}));
    if (result.error_code != 0) {
        result.errors.resize(std::min(result.errors.find('\n'), result.errors.size()));
        return std::unexpected(std::move(result.errors));
    }
    return std::move(result.output);
}

// Resolve the git directory after finding a .git entry in the work tree.
std::optional<std::string> gitDirectory(const std::stop_token stop_token) {
    if (!gitRootDepth()) return std::nullopt;
    auto output =
        git({"rev-parse", "--is-inside-work-tree", "--absolute-git-dir"}, std::string(no_optional_locks), stop_token);
    if (!output || !output->starts_with("true\n") || !output->ends_with('\n')) return std::nullopt;
    return output->substr(5, output->size() - 6);
}

// A private index in the git directory, removed on destruction, so the
// user's staged changes are never touched. It starts as a copy of the real
// index, which lets git rehash only the files whose stat data changed.
class TemporaryIndex {
    // Agents of one process can take snapshots at the same time.
    static inline std::atomic<unsigned> count = 0;

public:
    explicit TemporaryIndex(const std::string& git_directory)
        : path_(
              concat({git_directory, "/microcodex-index-", std::to_string(::getpid()), "-", std::to_string(++count)})) {
        if (const io::File index(git_directory + "/index"); index) {
            const io::File copy(path_, O_WRONLY | O_CREAT | O_TRUNC, 0600);
            if (copy) static_cast<void>(io::copyTo(copy.get(), index, 0));
        }
    }
    TemporaryIndex(const TemporaryIndex&) = delete;
    TemporaryIndex& operator=(const TemporaryIndex&) = delete;
    TemporaryIndex(TemporaryIndex&&) = delete;
    TemporaryIndex& operator=(TemporaryIndex&&) = delete;
    ~TemporaryIndex() { ::unlink(path_.c_str()); }

    // Stages the whole work tree into this index, then runs a git command that
    // reads the index and returns the one line it prints.
    [[nodiscard]] std::expected<std::string, std::string> stageAnd(
        const std::initializer_list<std::string_view> command, const std::stop_token stop_token) const {
        TRY_VOID(git({"add", "--all"}, variable(), stop_token));
        auto line = git(command, variable(), stop_token);
        if (line && !line->empty()) line->pop_back();
        return line;
    }

    [[nodiscard]] std::string variable() const { return "GIT_INDEX_FILE=" + path_; }

private:
    std::string path_;
};

}  // namespace

std::string captureWorkspaceSnapshot(const std::string_view key, const std::stop_token stop_token) {
    const std::optional<std::string> git_directory = gitDirectory(stop_token);
    if (!git_directory) return {};
    const TemporaryIndex index(*git_directory);
    auto tree = index.stageAnd({"write-tree"}, stop_token);
    if (!tree || !git({"update-ref", "refs/microcodex/" + std::string(key), *tree}, std::string(no_optional_locks),
                      stop_token)) {
        return {};
    }
    return std::move(*tree);
}

std::string workspaceChanges(const std::string_view snapshot, const std::stop_token stop_token) {
    const std::optional<std::string> git_directory = gitDirectory(stop_token);
    if (!git_directory) return {};
    const TemporaryIndex index(*git_directory);
    return index.stageAnd({"diff-index", "--cached", "--shortstat", "-M", snapshot}, stop_token).value_or("");
}

std::expected<void, std::string> restoreWorkspaceSnapshot(const std::string_view snapshot) {
    const std::optional<std::string> git_directory = gitDirectory({});
    if (!git_directory) {
        return std::unexpected("The working directory is not in a git work tree, so its files cannot be restored");
    }
    // Write the files as they are now, then move from that tree to the
    // snapshot the way a checkout switches branches: only the differences are
    // written or deleted.
    const TemporaryIndex index(*git_directory);
    TRY(current, index.stageAnd({"write-tree"}, {}));
    TRY_VOID(git({"read-tree", "-m", "-u", current, snapshot}, index.variable(), {}));
    return {};
}

}  // namespace microcodex

MICROCODEX_SIZE_END
