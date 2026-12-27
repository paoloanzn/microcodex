// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#include "app/terminal/path_mentions.h"

#include <pthread.h>

#include <fcntl.h>
#include <poll.h>
#include <sys/stat.h>
#include <sys/types.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <string_view>
#include <utility>

#include "app/terminal/composer.h"
#include "libmicrocodex/files_and_output.h"
#include "libmicrocodex/join_and_trim.h"
#include "libmicrocodex/sessions/slash_commands.h"
#include "libmicrocodex/size_optimization.h"
#include "libmicrocodex/text_encoding.h"

MICROCODEX_SIZE_BEGIN

namespace microcodex {

using namespace std::string_view_literals;

namespace {

// A window stops growing here. Shallow folders are read first, so what is
// missing from a huge one is deep in it, and typing a folder reaches it.
constexpr std::size_t maximum_window_bytes = std::size_t{128} * 1024;
// No path is longer, on Linux and macOS.
constexpr std::size_t longest_path = 4096;
// How long a new window may hold up the screen. Most are read by then, so
// their list appears at once instead of growing.
constexpr int first_wait_milliseconds = 16;
// Starts the path of a folder in SearchWindow::texts. No name has it.
constexpr char folder_mark = '\1';
// Folders of installed or generated files. They are listed but not entered.
// Each follows a zero, as names do in SearchWindow::texts.
constexpr std::string_view heavy_folders = "\0node_modules/\0__pycache__/\0venv/\0target/\0build/\0dist/"sv;

enum class Progress : std::uint8_t { Reading, Finished, Missing };

}  // namespace

// The screen and the thread that reads the folders share it without a lock:
// the thread only adds texts after `size`, and then raises it.
// NOLINTNEXTLINE(cppcoreguidelines-pro-type-member-init): `texts` is left as it is.
struct SearchWindow {
    std::atomic<int> owners = 2;
    std::atomic<std::size_t> size = 0;
    std::atomic<Progress> progress = Progress::Reading;
    // Zero-terminated: for every folder read, a mark with its path, and then
    // its names. Paths of folders end with '/', except an empty one for the
    // working directory, and so do names of folders. The first is the window's
    // own. Pages that are never written take no memory, so nothing clears them,
    // and there is room for one path and name past the maximum.
    std::array<char, maximum_window_bytes + (2 * longest_path)> texts;

    // The zero-terminated text that starts at a position.
    [[nodiscard]] const char* textAt(const std::size_t position) const {
        return std::span(texts).subspan(position).data();
    }
    void add(std::size_t& end, const std::string_view text) {
        const std::span<char> rest = std::span(texts).subspan(end);
        text.copy(rest.data(), text.size());
        rest[text.size()] = '\0';
        end += text.size();
    }
};

namespace {

// Goes through the names of a window.
struct NameReader {
    const SearchWindow& window;
    std::size_t position = 0;
    // The path of the last name's folder.
    const char* folder = nullptr;

    // The next name, or an empty one at `end`.
    std::string_view next(const std::size_t end) {
        while (position < end) {
            const std::string_view text = window.textAt(position);
            position += text.size() + 1;
            if (!text.starts_with(folder_mark)) return text;
            folder = text.substr(1).data();
        }
        return "";
    }
};

std::size_t depth(const std::string_view path) { return static_cast<std::size_t>(std::ranges::count(path, '/')); }

// Where `query` starts in `text`, ignoring case, or npos.
std::size_t findText(const std::string_view text, const std::string_view query) {
    for (std::size_t start = 0; start + query.size() <= text.size(); ++start) {
        if (equalsIgnoringCase(text.substr(start, query.size()), query)) return start;
    }
    return std::string_view::npos;
}

// Takes the letters that `text` has in the same order from the query.
void takeLetters(const std::string_view text, std::string_view& query) {
    for (const char c : text) {
        if (!query.empty() && lowercase(c) == lowercase(query.front())) query.remove_prefix(1);
    }
}

// Adds the names in a folder.
void readNames(SearchWindow& window, std::size_t& end, const char* const path, const bool top) {
    io::DirectoryReader reader(path);
    while (end < maximum_window_bytes) {
        const std::string_view name = reader.next();
        if (name.empty()) break;
        // Hidden names are kept only for the window's own folder. The composer
        // could not show or quote the others.
        if ((name[0] == '.' && !top) || name.contains('"') || ui::needsSafeDisplay(name)) continue;
        window.add(end, name);
        if (reader.isDirectory()) window.add(end, "/");
        ++end;
    }
}

// The next folder to enter among the names before `end`, or an empty name.
std::string_view nextFolder(NameReader& queue, const std::size_t end, const std::size_t deepest) {
    for (;;) {
        const std::string_view name = queue.next(end);
        if (name.empty()) return name;
        if (!name.ends_with('/') || name[0] == '.' || depth(queue.folder) >= deepest) continue;
        // With the zero before it, so that env/ is not taken for venv/.
        const std::string_view whole(queue.window.textAt(queue.position - name.size() - 2), name.size() + 1);
        if (findText(heavy_folders, whole) == std::string_view::npos) return name;
    }
}

// How well a path matches: 0 is not at all, and then less is better. Names that
// start with the query come first, then those that have it in them, then those
// in a folder that does, and then paths that have its letters in order.
std::size_t matchOrder(const std::string_view folder, std::string_view query, const std::string_view name) {
    const std::size_t place = findText(name, query);
    if (place != std::string_view::npos) return place == 0 ? 1 : 2;
    if (findText(folder, query) != std::string_view::npos) return 3;
    takeLetters(folder, query);
    takeLetters(name, query);
    return query.empty() ? 4 : 0;
}

}  // namespace

void PathMentions::Release::operator()(SearchWindow* window) const {
    // NOLINTNEXTLINE(cppcoreguidelines-owning-memory): the last of the two owners.
    if (--window->owners == 0) delete window;
}

// Reads the window's folder and then, level by level, the ones below it. The
// names found so far are also the queue of the folders left to read.
void* PathMentions::search(void* const shared) noexcept {
    const Window owned(static_cast<SearchWindow*>(shared));
    SearchWindow& window = *owned;
    std::size_t end = window.size;
    const char* const top = window.textAt(1);
    const char* folder = top;
    const std::size_t deepest = depth(top) + MAX_NESTING_LEVEL;
    NameReader queue{.window = window};
    dev_t device = 0;
    for (;;) {
        // Without a '/' after the path, so that a link is not followed: it can
        // lead back up. Other file systems, such as /proc and network shares,
        // are searched only when the user types their folder.
        struct stat info {};
        const char* path = *folder != '\0' ? folder : ".";
        const bool found = ::lstat(path, &info) == 0 && S_ISDIR(info.st_mode);
        if (folder == top) {
            if (!found) {
                window.progress = Progress::Missing;
                return nullptr;
            }
            device = info.st_dev;
        }
        if (found && info.st_dev == device) {
            if (folder != top) window.add(end, "/\0"sv);
            readNames(window, end, path, folder == top);
            window.size = end;
        }
        end = window.size;
        const std::string_view name = nextFolder(queue, end, deepest);
        if (name.empty() || end >= maximum_window_bytes || window.owners == 1) break;
        window.add(end, {&folder_mark, 1});
        folder = window.textAt(end);
        window.add(end, queue.folder);
        window.add(end, name.substr(0, name.size() - 1));
    }
    window.progress = Progress::Finished;
    return nullptr;
}

void PathMentions::close() {
    for (Window& window : windows_) window.reset();
    current_ = nullptr;
    size_ = 0;
    searching_ = false;
}

void PathMentions::dismiss() {
    close();
    dismissed_ = true;
}

// The window of a folder, from an earlier search or a new one.
const SearchWindow& PathMentions::window(const std::string_view folder) {
    for (const Window& window : windows_) {
        if (window && folder == window->textAt(1)) return *window;
    }
    Window& added = std::span(windows_)[next_window_++ % windows_.size()];
    // Without (), which would clear `texts` and so use its memory.
    // NOLINTNEXTLINE(cppcoreguidelines-owning-memory,cppcoreguidelines-pro-type-member-init): Release deletes it.
    added.reset(new SearchWindow);
    std::size_t end = 0;
    added->add(end, {&folder_mark, 1});
    added->add(end, folder.substr(0, longest_path));
    added->size = end + 1;
    // A folder on a dead network share can block for minutes, so nothing waits
    // for this thread.
    pthread_t thread{};
    if (::pthread_create(&thread, nullptr, &search, added.get()) == 0) {
        ::pthread_detach(thread);
    } else {
        search(added.get());
    }
    for (int waited = 0; waited < first_wait_milliseconds && added->progress == Progress::Reading; ++waited) {
        ::poll(nullptr, 0, 1);
    }
    return *added;
}

// Finds the best matches among the names read so far.
void PathMentions::rank(const std::string_view root, const std::string_view query) {
    NameReader reader{.window = *current_};
    const std::size_t end = current_->size;
    const std::span<Match> matches(matches_);
    size_ = 0;
    // The folder itself comes first, so that Enter can take it as it is.
    if (query.empty() && !root.empty()) matches[size_++] = {.order = 0, .folder = current_->textAt(1), .name = ""};
    for (;;) {
        const std::string_view name = reader.next(end);
        if (name.empty()) return;
        if (name[0] == '.' && !query.starts_with('.')) continue;
        const std::string_view folder = std::string_view(reader.folder).substr(root.size());
        const std::size_t order = matchOrder(folder, query, name);
        if (order == 0) continue;
        // Then the less deep ones, and then by name.
        const Match match{.order = (order * longest_path) + depth(folder),
                          .folder = reader.folder,
                          .name = current_->textAt(reader.position - name.size() - 1)};
        const auto before = [&match](const Match& other) {
            return match.order != other.order ? match.order < other.order : std::strcmp(match.name, other.name) < 0;
        };
        std::size_t index = size_;
        // The last match is a spare one, which the next replaces.
        for (; index > 0 && before(matches[index - 1]); --index) matches[index] = matches[index - 1];
        matches[index] = match;
        if (size_ + 1 < matches.size()) ++size_;
    }
}

// Smaller as a function than as a part of the main loop.
[[gnu::noinline]] bool PathMentions::update(ui::Composer& composer, const bool edited, std::size_t& selected) {
    if (!edited) {
        if (!searching_ || current_->progress == Progress::Reading) return false;
        // A list the user is choosing from must not move under the selection.
        if (selected != 0) {
            searching_ = false;
            return true;
        }
    }

    // Shown in the composer, as the model's tools do not know what `~` means.
    if (composer.text().substr(0, composer.cursor()).ends_with("@~/")) {
        composer.replaceBeforeCursor(composer.cursor() - 2, io::environmentValue("HOME"));
        composer.insertText("/");
    }

    // The mention that ends at the cursor: `@"path`, or `@path` without blanks.
    const std::string_view text = composer.text();
    const std::string_view before = text.substr(0, composer.cursor());
    std::size_t path = before.rfind('"') + 1;
    start_ = path - 2;
    if (path < 2 || before[start_] != '@') {
        for (path = before.size(); path > 0 && !isSpace(before[path - 1]);) --path;
        start_ = path++;
    }
    const bool open = path <= before.size() && before[start_] == '@' && (start_ == 0 || isSpace(before[start_ - 1])) &&
                      (before.size() == text.size() || isSpace(text[before.size()]));
    if (!open) dismissed_ = false;
    if (!open || dismissed_) {
        close();
        return edited;
    }

    const std::string_view typed = before.substr(path);
    // The deepest folder of the path that exists. What follows it is searched
    // for, so `@term/comp` finds app/terminal/composer.cpp.
    std::size_t folder_size = typed.rfind('/') + 1;
    for (;; folder_size = typed.rfind('/', folder_size - 2) + 1) {
        current_ = &window(typed.substr(0, folder_size));
        const Progress progress = current_->progress;
        searching_ = progress == Progress::Reading;
        if (progress != Progress::Missing || folder_size < 2) break;
    }
    rank(typed.substr(0, folder_size), typed.substr(folder_size));
    if (selected >= size_) selected = 0;
    return true;
}

OpenPicker PathMentions::list(const int width) const {
    // A row starts with two cells for the mark of the selected one.
    const auto columns = static_cast<std::size_t>(std::max(width - 6, 1));
    OpenPicker list{.title = "Files and folders", .options = {}};
    for (const Match& match : std::span(matches_).first(size_)) {
        std::string path = concat({match.folder, match.name});
        // The end of a path says more than its start.
        if (path.size() > columns) path.replace(0, previousUtf8(path, path.size() - columns + 1), "…");
        list.options.push_back({.label = std::move(path), .description = {}, .command = {}});
    }
    return list;
}

bool PathMentions::insert(ui::Composer& composer, const std::size_t index, const bool finish) const {
    const Match& match = std::span(matches_)[index];
    const std::string_view folder = match.folder;
    const std::string_view name = match.name;
    if (composer.attachImage(concat({folder, name}), start_)) {
        composer.insertText(" ");
        return true;
    }
    const bool quote = folder.contains(' ') || name.contains(' ');
    const std::string_view typed = composer.text().substr(start_ + 1, composer.cursor() - start_ - 1);
    if (finish && typed.size() == folder.size() + name.size() && typed.starts_with(folder) && typed.ends_with(name)) {
        return false;
    }
    composer.replaceBeforeCursor(start_, quote ? "@\"" : "@");
    composer.insertText(folder);
    composer.insertText(name);
    if (finish || !(name.empty() || name.ends_with('/'))) composer.insertText(quote ? "\" " : " ");
    return true;
}

}  // namespace microcodex

MICROCODEX_SIZE_END
