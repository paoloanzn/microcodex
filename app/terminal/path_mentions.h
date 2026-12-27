// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <array>
#include <cstddef>
#include <memory>
#include <string_view>

#include "app/terminal/composer.h"
#include "libmicrocodex/sessions/slash_commands.h"

namespace microcodex {

// How many levels of folders below its own folder a search window covers.
// NOLINTNEXTLINE(readability-identifier-naming): named as a setting that stands out.
inline constexpr std::size_t MAX_NESTING_LEVEL = 4;

// The names in one folder and the folders below it, down to MAX_NESTING_LEVEL.
struct SearchWindow;

// The list of paths for the `@` mention being typed. The folder part of the
// mention says which window is searched, and the rest filters its names, so
// typing a folder slides the window there. Windows are read on threads of their
// own and kept while the mention is open. Without one this holds no memory.
class PathMentions {
public:
    // Follows the composer, when it may have been edited, and the running
    // search. Returns whether the list may have changed. The selection goes
    // back to the first path when it is not on the list any more.
    bool update(ui::Composer& composer, bool edited, std::size_t& selected);
    // Whether update() can find more without any new typing.
    [[nodiscard]] bool searching() const { return searching_; }
    // Keeps the list closed until the cursor leaves this mention.
    void dismiss();

    // The number of matches, best first.
    [[nodiscard]] std::size_t size() const { return size_; }
    // The list, with paths shortened to fit a screen of this width. Folders end with '/'.
    [[nodiscard]] OpenPicker list(int width) const;
    // Puts a path in the composer. A finished one gets a blank after it;
    // otherwise a folder stays open for more typing. An image is attached
    // instead. Returns false when the mention to finish is already typed in full.
    bool insert(ui::Composer& composer, std::size_t index, bool finish) const;

private:
    struct Release {
        void operator()(SearchWindow* window) const;
    };
    using Window = std::unique_ptr<SearchWindow, Release>;
    // Two texts in the window. Together they are the path.
    struct Match {
        std::size_t order;
        const char* folder;
        const char* name;
    };

    // Runs on a thread of its own.
    static void* search(void* shared) noexcept;
    const SearchWindow& window(std::string_view folder);
    void rank(std::string_view root, std::string_view query);
    void close();

    // The next window replaces the oldest one.
    std::array<Window, 8> windows_;
    std::size_t next_window_ = 0;
    const SearchWindow* current_ = nullptr;
    // One more than are listed.
    std::array<Match, 51> matches_{};
    std::size_t size_ = 0;
    // Where the mention starts in the composer.
    std::size_t start_ = 0;
    bool searching_ = false;
    bool dismissed_ = false;
};

}  // namespace microcodex
