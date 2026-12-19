// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <expected>
#include <stop_token>
#include <string>
#include <string_view>

namespace microcodex {

// A workspace snapshot is a git tree object holding every file of the git
// work tree around the working directory: tracked files and untracked files
// that are not ignored, as they are on disk. Writing one never changes the
// index, HEAD or any branch. A reference, refs/microcodex/<key>, keeps the
// tree from being pruned by `git gc`.
//
// Returns the tree's object ID, or an empty string when the working directory
// is not in a git work tree, git is not installed or the snapshot failed.
std::string captureWorkspaceSnapshot(std::string_view key, std::stop_token stop_token);

// Makes the files of the work tree around the working directory match the
// tree `snapshot`: changed files are rewritten, missing ones are created and
// files the snapshot does not hold are deleted. Ignored files and the index
// are left as they are.
std::expected<void, std::string> restoreWorkspaceSnapshot(std::string_view snapshot);

}  // namespace microcodex
