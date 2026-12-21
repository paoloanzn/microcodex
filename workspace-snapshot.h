// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <sys/stat.h>
#include <unistd.h>

#include <cstddef>
#include <expected>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>

namespace microcodex {

// Number of parents to the nearest .git entry, including worktrees
// where .git is a file. Hooks and snapshots must agree on this boundary.
// Relative paths avoid mapping a cwd buffer on every turn.
inline std::optional<std::size_t> gitRootDepth() {
    std::string up;
    struct stat here {};
    if (::stat(".", &here) != 0) return std::nullopt;
    for (std::size_t depth = 0;; ++depth) {
        up += ".git";
        if (::access(up.c_str(), F_OK) == 0) return depth;
        up.resize(up.size() - 4);
        up += "../";
        struct stat parent {};
        if (::stat(up.c_str(), &parent) != 0 || (here.st_dev == parent.st_dev && here.st_ino == parent.st_ino))
            return std::nullopt;
        here = parent;
    }
}

// A workspace snapshot is a git tree object holding every file of the git
// work tree around the working directory: tracked files and untracked files
// that are not ignored, as they are on disk. Writing one never changes the
// index, HEAD or any branch. A reference, refs/microcodex/<key>, keeps the
// tree from being pruned by `git gc`.
//
// Returns the tree's object ID, or an empty string if git is unavailable
// or the snapshot failed. Call only when gitRootDepth() found a work tree.
std::string captureWorkspaceSnapshot(std::string_view key, std::stop_token stop_token);

// Makes the files of the work tree around the working directory match the
// tree `snapshot`: changed files are rewritten, missing ones are created and
// files the snapshot does not hold are deleted. Ignored files and the index
// are left as they are.
std::expected<void, std::string> restoreWorkspaceSnapshot(std::string_view snapshot);

}  // namespace microcodex
