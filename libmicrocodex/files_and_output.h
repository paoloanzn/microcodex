// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#pragma once

// Small POSIX and stdio replacements for <fstream>, <iostream>, <sstream> and
// <filesystem>. The standard streams link the library's locale machinery, which
// is the largest part of a static executable that only reads and writes bytes.
// Paths are plain strings.

#include <dirent.h>
#include <limits.h>  // NOLINT(modernize-deprecated-headers): POSIX declares PATH_MAX here.

#include <fcntl.h>
#include <poll.h>    // IWYU pragma: keep
#include <stdlib.h>  // NOLINT(modernize-deprecated-headers): POSIX declares realpath here.
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <expected>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

#include "libmicrocodex/join_and_trim.h"

namespace microcodex::io {

// "operation: reason", with the reason of the last system call that failed.
inline std::string systemError(const std::string_view operation, const int error_number = errno) {
    return concat({operation, ": ", std::generic_category().message(error_number)});
}

// The variable's value, or an empty view when it is not set.
inline std::string_view environmentValue(const char* name) {
    const char* value = std::getenv(name);
    return value != nullptr ? std::string_view(value) : std::string_view{};
}

// `name` inside `directory`.
inline std::string join(const std::string_view directory, const std::string_view name) {
    return concat({directory, directory.empty() || directory.ends_with('/') ? "" : "/", name});
}

inline bool isRegularFile(const std::string& path) {
    struct stat info {};
    return ::stat(path.c_str(), &info) == 0 && S_ISREG(info.st_mode);
}

inline bool isDirectory(const std::string& path) {
    struct stat info {};
    return ::stat(path.c_str(), &info) == 0 && S_ISDIR(info.st_mode);
}

// The size of a regular file. Without one errno says why.
inline std::optional<std::uint64_t> fileSize(const std::string& path) {
    struct stat info {};
    if (::stat(path.c_str(), &info) != 0) return std::nullopt;
    if (S_ISREG(info.st_mode)) return static_cast<std::uint64_t>(info.st_size);
    errno = S_ISDIR(info.st_mode) ? EISDIR : ENOTSUP;
    return std::nullopt;
}

// The working directory. When it is empty errno says why.
inline std::string currentDirectory() {
    std::string path(PATH_MAX, '\0');
    if (::getcwd(path.data(), path.size()) == nullptr) return {};
    // A copy, so that a caller that keeps it does not keep the whole buffer.
    return path.substr(0, path.find('\0'));
}

// The absolute path without links, "." and "..". When it is empty errno says why.
inline std::string canonicalPath(const std::string& path) {
    std::string canonical(PATH_MAX, '\0');
    if (::realpath(path.c_str(), canonical.data()) == nullptr) return {};
    return canonical.substr(0, canonical.find('\0'));
}

// Creates a directory and the ones missing above it. Returns whether there was
// any to create, or nothing when that failed and errno says why.
inline std::optional<bool> createDirectories(const std::string& path) {
    if (isDirectory(path)) return false;
    for (std::size_t end = 0; end != std::string::npos;) {
        end = path.find('/', end + 1);
        const std::string directory = path.substr(0, end);
        if (!isDirectory(directory) && ::mkdir(directory.c_str(), 0777) != 0 && !isDirectory(directory)) {
            return std::nullopt;
        }
    }
    return true;
}

// The names in a directory, in no particular order and without "." and "..".
class DirectoryReader {
public:
    explicit DirectoryReader(const char* path) : directory_(::opendir(path)), error_(directory_ ? 0 : errno) {}
    explicit DirectoryReader(const std::string& path) : DirectoryReader(path.c_str()) {}

    // The next name, or an empty one at the end and after an error. It is
    // valid until the next call.
    std::string_view next() {
        while (directory_) {
            errno = 0;
            // NOLINTNEXTLINE(concurrency-mt-unsafe): safe for a stream of one thread.
            entry_ = ::readdir(directory_.get());
            if (entry_ == nullptr) {
                error_ = errno;
                directory_.reset();
                break;
            }
            // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-array-to-pointer-decay): a C string.
            const std::string_view name = entry_->d_name;
            if (name != "." && name != "..") return name;
        }
        return {};
    }
    // Whether the last name is a directory, or a link to one.
    [[nodiscard]] bool isDirectory() const {
        if (entry_->d_type != DT_LNK && entry_->d_type != DT_UNKNOWN) return entry_->d_type == DT_DIR;
        struct stat info {};
        // An open stream has a descriptor, and d_name is a C string.
        // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-array-to-pointer-decay,clang-analyzer-unix.StdCLibraryFunctions)
        return ::fstatat(::dirfd(directory_.get()), entry_->d_name, &info, 0) == 0 && S_ISDIR(info.st_mode);
    }
    // The errno of the failure that ended the list early, or zero.
    [[nodiscard]] int error() const { return error_; }

private:
    struct Close {
        void operator()(DIR* directory) const { ::closedir(directory); }
    };
    std::unique_ptr<DIR, Close> directory_;
    const dirent* entry_ = nullptr;
    int error_;
};

// An open file descriptor, closed on destruction unless it was borrowed.
class File {
public:
    explicit File(const std::string& path, const int flags = O_RDONLY, const mode_t mode = 0666)
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): open(2) is variadic for its mode argument.
        : descriptor_(::open(path.c_str(), flags | O_CLOEXEC, mode)) {}
    // Uses a descriptor owned elsewhere, such as STDIN_FILENO.
    static File borrow(const int descriptor) { return {descriptor, false}; }
    // Takes over a descriptor that open(2) did not make, such as a socket.
    static File adopt(const int descriptor) { return {descriptor, true}; }
    // No file. Assigning File() closes the one that was open.
    File() = default;

    File(const File&) = delete;
    File& operator=(const File&) = delete;
    File(File&& other) noexcept : descriptor_(std::exchange(other.descriptor_, -1)), owned_(other.owned_) {}
    File& operator=(File&& other) noexcept {
        File taken(std::move(other));
        std::swap(descriptor_, taken.descriptor_);
        std::swap(owned_, taken.owned_);
        return *this;
    }
    ~File() {
        if (descriptor_ >= 0 && owned_) ::close(descriptor_);
    }

    explicit operator bool() const { return descriptor_ >= 0; }
    [[nodiscard]] int get() const { return descriptor_; }

    [[nodiscard]] std::optional<std::uint64_t> size() const {
        struct stat info {};
        if (::fstat(descriptor_, &info) != 0) return std::nullopt;
        return static_cast<std::uint64_t>(info.st_size);
    }

    // Reads up to `limit` bytes from `offset`; fewer at the end of the file.
    [[nodiscard]] std::optional<std::string> readAt(const std::uint64_t offset, const std::size_t limit) const {
        std::string data(limit, '\0');
        std::size_t done = 0;
        while (done < limit) {
            const ssize_t count = ::pread(descriptor_, &data[done], limit - done, static_cast<off_t>(offset + done));
            if (count < 0) return std::nullopt;
            if (count == 0) break;
            done += static_cast<std::size_t>(count);
        }
        data.resize(done);
        return data;
    }

private:
    File(const int descriptor, const bool owned) : descriptor_(descriptor), owned_(owned) {}

    int descriptor_ = -1;
    bool owned_ = true;
};

inline bool canOpen(const std::string& path) { return static_cast<bool>(File(path)); }

// Reads up to `limit` bytes from `offset`; nullopt if the file cannot be read.
inline std::optional<std::string> readAt(const std::string& path, const std::uint64_t offset, const std::size_t limit) {
    const File file(path);
    if (!file) return std::nullopt;
    return file.readAt(offset, limit);
}

inline std::optional<std::string> readAll(const std::string& path) {
    const File file(path);
    if (!file) return std::nullopt;
    const std::optional<std::uint64_t> size = file.size();
    if (!size) return std::nullopt;
    return file.readAt(0, static_cast<std::size_t>(*size));
}

// Writes all of `content`, retrying after EINTR. On failure errno says why.
inline bool writeAll(const int descriptor, std::string_view content) {
    while (!content.empty()) {
        const ssize_t count = ::write(descriptor, content.data(), content.size());
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) return false;
        content.remove_prefix(static_cast<std::size_t>(count));
    }
    return true;
}

// Creates or truncates the file, like std::ofstream with std::ios::trunc.
inline std::expected<void, std::string> writeFile(const std::string& path, const std::string_view content) {
    const File file(path, O_WRONLY | O_CREAT | O_TRUNC);
    if (!file) return std::unexpected("Could not create file");
    if (!writeAll(file.get(), content)) return std::unexpected("Failed to write to file");
    return {};
}

// Copies `from`, from `offset` to its end, to `descriptor` in bounded chunks.
// Returns the number of bytes copied, or nothing when a read or write failed.
inline std::optional<std::uint64_t> copyTo(const int descriptor, const File& from, const std::uint64_t offset) {
    for (std::uint64_t position = offset;;) {
        std::optional<std::string> chunk = from.readAt(position, std::size_t{64} * 1024);
        if (!chunk) return std::nullopt;
        if (chunk->empty()) return position - offset;
        if (!writeAll(descriptor, *chunk)) return std::nullopt;
        position += chunk->size();
    }
}

// std::getline over a file with a bounded buffer: lines end at '\n', which is
// not included, and a last line without one is still returned.
class LineReader {
public:
    explicit LineReader(const std::string& path) : file_(path) {}
    explicit LineReader(File file) : file_(std::move(file)) {}

    explicit operator bool() const { return static_cast<bool>(file_); }

    // Whether getline() has something to read, or the input has ended. Waits
    // up to `milliseconds` for it.
    [[nodiscard]] bool ready(const int milliseconds) const {
        pollfd input{.fd = file_.get(), .events = POLLIN, .revents = 0};
        return position_ != buffer_.size() || ::poll(&input, 1, milliseconds) > 0;
    }

    bool getline(std::string& line) {
        line.clear();
        bool read_any = false;
        for (;;) {
            if (position_ == buffer_.size()) {
                buffer_.resize(buffer_bytes);
                ssize_t count = -1;
                while (file_ && (count = ::read(file_.get(), buffer_.data(), buffer_.size())) < 0 && errno == EINTR) {}
                buffer_.resize(count > 0 ? static_cast<std::size_t>(count) : 0);
                position_ = 0;
                if (count <= 0) return read_any;
            }
            const std::string_view rest = std::string_view(buffer_).substr(position_);
            const std::size_t newline = rest.find('\n');
            read_any = true;
            if (newline != std::string_view::npos) {
                line.append(rest.substr(0, newline));
                position_ += newline + 1;
                return true;
            }
            line.append(rest);
            position_ = buffer_.size();
        }
    }

private:
    static constexpr std::size_t buffer_bytes = std::size_t{64} * 1024;

    File file_;
    std::string buffer_;
    std::size_t position_ = 0;
};

struct Flush {};
inline constexpr Flush flush{};

// A minimal `<<` printer over a C stdio stream.
class Printer {
public:
    explicit Printer(std::FILE* stream) : stream_(stream) {}

    Printer& operator<<(const std::string_view text) {
        // Write errors are ignored, as they were with std::cout.
        static_cast<void>(std::fwrite(text.data(), 1, text.size(), stream_));
        return *this;
    }
    Printer& operator<<(const std::string& text) { return *this << std::string_view(text); }
    Printer& operator<<(const char* text) { return *this << std::string_view(text); }
    Printer& operator<<(const char character) {
        static_cast<void>(std::fputc(character, stream_));
        return *this;
    }
    template <std::integral Integer>
        requires(!std::same_as<Integer, char> && !std::same_as<Integer, bool>)
    Printer& operator<<(const Integer value) {
        return *this << std::to_string(value);
    }
    Printer& operator<<(Flush /*unused*/) {
        static_cast<void>(std::fflush(stream_));
        return *this;
    }

private:
    std::FILE* stream_;
};

inline Printer& out() {
    static Printer printer(stdout);
    return printer;
}

inline Printer& err() {
    static Printer printer(stderr);
    return printer;
}

}  // namespace microcodex::io
