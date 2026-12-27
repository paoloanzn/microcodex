// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#include "app/terminal/path_mentions.h"

#include <sys/stat.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include "app/terminal/composer.h"
#include "libmicrocodex/files_and_output.h"
#include "libmicrocodex/join_and_trim.h"
#include "libmicrocodex/size_optimization.h"

MICROCODEX_SIZE_BEGIN

namespace microcodex {

namespace {

// A window stops growing here. Shallow folders are read first, so what is
// missing from a huge one is deep in it, and typing a folder reaches it.
constexpr std::size_t maximum_window_bytes = std::size_t{256} * 1024;
constexpr std::size_t maximum_windows = 8;
constexpr std::size_t maximum_matches = 50;
// How long a new window may hold up the screen. Most are read by then, so
// their list appears at once instead of growing.
constexpr std::chrono::milliseconds first_wait{16};

// Folders of installed or generated files. They are listed but not entered.
constexpr std::array<std::string_view, 6> heavy_folders{"node_modules/", "__pycache__/", "venv/",
                                                        "target/",       "build/",       "dist/"};

// The names found in one folder: those in SearchWindow::names between the end
// of the previous listing and `end`.
struct Listing {
    std::uint32_t parent = 0;
    // The folder's own name in `names`. The window's folder has none.
    std::uint32_t name = 0;
    std::uint32_t end = 0;
    std::uint32_t level = 0;
};

}  // namespace

struct SearchWindow {
    explicit SearchWindow(const std::string_view path) : folder(path) {}

    // Empty for the working directory, else it ends with '/'.
    const std::string folder;
    std::atomic<bool> abandoned = false;

    std::mutex mutex;
    std::condition_variable ended;
    // Zero-terminated names. Those of folders end with '/'. Full paths would
    // take several times as much.
    std::string names;
    std::vector<Listing> listings;
    bool missing = false;
    bool finished = false;

    // The path of a listing's folder, relative to the window's.
    [[nodiscard]] std::string path(const Listing& listing) const {
        if (listing.level == 0) return {};
        return path(listings[listing.parent]) + &names[listing.name];
    }
};

namespace {

// Reads the folder at `path` and adds its names to the window. Returns false
// when it cannot be read.
bool readFolder(SearchWindow& window, const std::string& path, Listing listing) {
    io::DirectoryReader reader(path);
    if (reader.error() != 0) return false;
    const std::size_t limit = maximum_window_bytes - window.names.size();
    std::string found;
    while (found.size() < limit && !window.abandoned) {
        const std::optional<std::string> name = reader.next();
        if (!name) break;
        // Hidden names are kept only for the window's own folder.
        if (name->front() == '.' && listing.level != 0) continue;
        // The composer could not show or quote these.
        if (name->contains('"') || ui::needsSafeDisplay(*name)) continue;
        found += *name;
        if (reader.isDirectory()) found += '/';
        found += '\0';
    }
    if (found.empty() && listing.level != 0) return true;
    const std::scoped_lock lock(window.mutex);
    window.names += found;
    listing.end = static_cast<std::uint32_t>(window.names.size());
    window.listings.push_back(listing);
    return true;
}

// Reads the window's folder and then, level by level, the ones below it. The
// names found so far are also the queue of the folders left to read. Only this
// thread changes the window, so it locks just to write.
void search(SearchWindow& window) {
    const std::string root = window.folder.empty() ? "." : window.folder;
    struct stat root_info {};
    if (::stat(root.c_str(), &root_info) != 0 || !readFolder(window, root, {})) {
        const std::scoped_lock lock(window.mutex);
        window.missing = true;
        return;
    }
    std::uint32_t parent = 0;
    for (std::size_t position = 0; position < window.names.size();) {
        if (window.names.size() >= maximum_window_bytes || window.abandoned) return;
        while (position >= window.listings[parent].end) ++parent;
        const Listing listing{
            .parent = parent, .name = static_cast<std::uint32_t>(position), .level = window.listings[parent].level + 1};
        if (listing.level > MAX_NESTING_LEVEL) return;
        const std::string_view name = &window.names[position];
        position += name.size() + 1;
        if (!name.ends_with('/') || name.starts_with('.')) continue;
        if (std::ranges::find(heavy_folders, name) != heavy_folders.end()) continue;
        std::string path = concat({window.folder, window.path(listing)});
        // Without the last '/', a link is not followed: it can lead back up.
        path.pop_back();
        struct stat info {};
        // Other file systems, such as /proc and network shares, are searched
        // only when the user types their folder.
        if (::lstat(path.c_str(), &info) != 0 || !S_ISDIR(info.st_mode) || info.st_dev != root_info.st_dev) continue;
        readFolder(window, path, listing);
    }
}

void startSearch(const std::shared_ptr<SearchWindow>& window) {
    const auto finish = [](SearchWindow& ended) {
        const std::scoped_lock lock(ended.mutex);
        ended.finished = true;
        ended.ended.notify_all();
    };
    try {
        // A folder on a dead network share can block for minutes, so nothing
        // waits for this thread. It shares only the window with the screen.
        std::thread([window, finish] {
            search(*window);
            finish(*window);
        }).detach();
    } catch (const std::system_error&) {
        // The list stays empty. The path can still be typed.
        finish(*window);
    }
}

// How well a path matches, best first, or nothing when it does not.
enum class Rank : std::uint8_t { NameStart, Name, Path, Letters };

std::optional<Rank> rankPath(const std::string_view path, const std::string_view query) {
    const auto same = [](const char left, const char right) { return lowercase(left) == lowercase(right); };
    const auto find = [&](const std::string_view text) {
        return static_cast<std::size_t>(std::ranges::search(text, query, same).begin() - text.begin());
    };
    const std::string_view name = path.substr(path.substr(0, path.size() - 1).rfind('/') + 1);
    const std::size_t place = find(name);
    if (place == 0) return Rank::NameStart;
    if (place != name.size()) return Rank::Name;
    if (find(path) != path.size()) return Rank::Path;
    std::size_t letters = 0;
    for (const char c : path) {
        if (letters < query.size() && same(c, query[letters])) ++letters;
    }
    if (letters == query.size()) return Rank::Letters;
    return std::nullopt;
}

// The best matches among the names found so far.
std::vector<std::string> bestMatches(const SearchWindow& window, const std::string_view query) {
    struct Match {
        Rank rank;
        std::uint32_t level;
        std::string path;
        auto operator<=>(const Match&) const = default;
    };
    std::vector<Match> best;
    const bool with_hidden = query.starts_with('.');
    std::size_t position = 0;
    for (const Listing& listing : window.listings) {
        Match match{.rank = {}, .level = listing.level, .path = window.path(listing)};
        const std::size_t folder_size = match.path.size();
        while (position < listing.end) {
            const std::string_view name = &window.names[position];
            position += name.size() + 1;
            if (name.front() == '.' && !with_hidden) continue;
            match.path.resize(folder_size);
            match.path += name;
            const std::optional<Rank> rank = rankPath(match.path, query);
            if (!rank) continue;
            match.rank = *rank;
            if (best.size() == maximum_matches) {
                if (match >= best.back()) continue;
                best.pop_back();
            }
            best.insert(std::ranges::upper_bound(best, match), match);
        }
    }
    std::vector<std::string> paths;
    // The folder itself comes first, so that Enter can take it as it is.
    if (query.empty() && !window.folder.empty() && !window.listings.empty()) paths.push_back(window.folder);
    for (const Match& match : best) paths.push_back(window.folder + match.path);
    return paths;
}

struct Mention {
    std::size_t start = 0;
    std::string_view path;
    bool quoted = false;
};

// The mention that ends at the cursor: `@path` after a blank or at the start,
// or `@"path` for one with blanks in it.
std::optional<Mention> mentionAt(const std::string_view text, const std::size_t cursor) {
    if (cursor < text.size() && !isSpace(text[cursor])) return std::nullopt;
    const std::string_view before = text.substr(0, cursor);
    const std::size_t word = before.find_last_of(all_whitespace) + 1;
    const std::size_t quote = before.rfind("@\"");
    if (quote != std::string_view::npos && (quote == 0 || isSpace(before[quote - 1])) &&
        before.find_first_of("\"\n", quote + 2) == std::string_view::npos) {
        return Mention{.start = quote, .path = before.substr(quote + 2), .quoted = true};
    }
    if (!before.substr(word).starts_with('@') || before.substr(word).contains('"')) return std::nullopt;
    return Mention{.start = word, .path = before.substr(word + 1)};
}

}  // namespace

void PathMentions::close() {
    for (const auto& window : windows_) window->abandoned = true;
    // Assigning empty ones also frees their memory.
    windows_ = {};
    matches_ = {};
    typed_ = {};
    selected_ = 0;
    open_ = false;
    searching_ = false;
}

void PathMentions::dismiss() {
    close();
    dismissed_ = true;
}

// The window of a folder, from an earlier search or a new one.
std::shared_ptr<SearchWindow> PathMentions::window(const std::string_view folder) {
    const auto known =
        std::ranges::find(windows_, folder, [](const auto& window) -> std::string_view { return window->folder; });
    if (known != windows_.end()) {
        std::rotate(known, known + 1, windows_.end());
        return windows_.back();
    }
    if (windows_.size() == maximum_windows) {
        windows_.front()->abandoned = true;
        windows_.erase(windows_.begin());
    }
    windows_.push_back(std::make_shared<SearchWindow>(folder));
    const std::shared_ptr<SearchWindow>& added = windows_.back();
    startSearch(added);
    std::unique_lock lock(added->mutex);
    added->ended.wait_for(lock, first_wait, [&] { return added->finished; });
    return added;
}

bool PathMentions::update(const std::string_view text, const std::size_t cursor) {
    const std::optional<Mention> mention = mentionAt(text, cursor);
    if (!mention) dismissed_ = false;
    if (!mention || dismissed_) {
        const bool changed = !matches_.empty();
        if (open_) close();
        return changed;
    }
    const bool typed = !open_ || typed_ != mention->path || quoted_ != mention->quoted;
    // A list the user is choosing from must not move under the selection.
    if (selected_ != 0) searching_ = false;
    if (!typed && !searching_) return false;
    open_ = true;
    typed_ = mention->path;
    quoted_ = mention->quoted;
    start_ = mention->start;

    std::string path = typed_;
    const std::string_view home = io::environmentValue("HOME");
    if (path.starts_with("~/") && !home.empty()) path.replace(0, 1, home);
    // The deepest folder of the path that exists. What follows it is searched
    // for, so `@term/comp` finds app/terminal/composer.cpp.
    std::size_t split = path.rfind('/') + 1;
    for (;; split = path.rfind('/', split - 2) + 1) {
        const std::shared_ptr<SearchWindow> searched = window(std::string_view(path).substr(0, split));
        const std::scoped_lock lock(searched->mutex);
        if (searched->missing && split > 1) continue;
        searching_ = !searched->finished;
        if (!typed && searched->names.size() == searched_bytes_) return false;
        searched_bytes_ = searched->names.size();
        std::vector<std::string> found = bestMatches(*searched, std::string_view(path).substr(split));
        if (typed) selected_ = 0;
        if (found == matches_) return typed;
        matches_ = std::move(found);
        return true;
    }
}

std::optional<PathMentions::Completion> PathMentions::complete(const bool finish) const {
    const std::string& path = matches_[selected_];
    if (finish && !quoted_ && path == typed_) return std::nullopt;
    const bool quote = quoted_ || path.find_first_of(all_whitespace) != std::string::npos;
    const bool ended = finish || !path.ends_with('/');
    return Completion{.start = start_,
                      .text = concat({quote ? "@\"" : "@", path, quote && ended ? "\"" : "", ended ? " " : ""})};
}

}  // namespace microcodex

MICROCODEX_SIZE_END
