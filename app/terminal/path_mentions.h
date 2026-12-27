// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace microcodex {

// How many levels of folders below its own folder a search window covers.
// NOLINTNEXTLINE(readability-identifier-naming): named as a setting that stands out.
inline constexpr std::size_t MAX_NESTING_LEVEL = 4;

// The file and folder names of one folder, down to MAX_NESTING_LEVEL.
struct SearchWindow;

// The list of paths for the `@` mention being typed. The folder part of the
// mention says which window is searched, and the rest filters its names, so
// typing a folder slides the window there. Windows are read on threads of their
// own and kept while the mention is open. Without one this holds no memory.
class PathMentions {
public:
    PathMentions() = default;
    PathMentions(const PathMentions&) = delete;
    PathMentions& operator=(const PathMentions&) = delete;
    PathMentions(PathMentions&&) = delete;
    PathMentions& operator=(PathMentions&&) = delete;
    ~PathMentions() { close(); }

    // Follows the composer and the running searches. Returns whether the list
    // changed. Cheap when nothing did.
    bool update(std::string_view text, std::size_t cursor);
    // Whether update() can find more without any new typing.
    [[nodiscard]] bool searching() const { return searching_; }
    // Keeps the list closed until the cursor leaves this mention.
    void dismiss();

    // The best matches first. Folders end with '/'.
    [[nodiscard]] const std::vector<std::string>& matches() const { return matches_; }
    [[nodiscard]] std::size_t selected() const { return selected_; }
    void select(const std::size_t index) { selected_ = index; }

    struct Completion {
        // Where the mention starts. It ends at the cursor.
        std::size_t start = 0;
        std::string text;
    };
    // The mention with the selected path. A finished one ends with a space;
    // otherwise a folder stays open for more typing. Nothing when the mention
    // to finish is already typed in full.
    [[nodiscard]] std::optional<Completion> complete(bool finish) const;

private:
    void close();
    std::shared_ptr<SearchWindow> window(std::string_view folder);

    // Least recently used first.
    std::vector<std::shared_ptr<SearchWindow>> windows_;
    std::vector<std::string> matches_;
    std::size_t selected_ = 0;
    // The path typed so far, without the '@' and a quote after it.
    std::string typed_;
    std::size_t start_ = 0;
    // How much of the window the matches were taken from.
    std::size_t searched_bytes_ = 0;
    bool open_ = false;
    bool quoted_ = false;
    bool searching_ = false;
    bool dismissed_ = false;
};

}  // namespace microcodex
