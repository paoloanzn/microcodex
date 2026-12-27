// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#include "libmicrocodex/dictation/recording.h"

#include <stdio.h>  // NOLINT(modernize-deprecated-headers): POSIX declares popen here.

#include <fcntl.h>
#include <signal.h>  // NOLINT(modernize-deprecated-headers): POSIX declares pthread_sigmask here.

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <expected>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

#include "libmicrocodex/error_return.h"
#include "libmicrocodex/files_and_output.h"
#include "libmicrocodex/http.h"
#include "libmicrocodex/join_and_trim.h"
#include "libmicrocodex/json.h"
#include "libmicrocodex/login/saved_credentials.h"
#include "libmicrocodex/size_optimization.h"

MICROCODEX_SIZE_BEGIN

namespace microcodex {

namespace {

using namespace std::string_view_literals;

// The recording is held in memory while it is sent. Two minutes are 3.84 MB of
// WAV; the second limit is for a device that delivers faster than real time.
constexpr std::chrono::minutes longest_recording{2};
constexpr std::uint64_t maximum_audio_bytes = 4'000'000;

// The system's own programs record, so no audio library is linked or loaded.
// The shell command writes to its stdout until its stdin has a line or ends.
#ifdef __APPLE__
// AVAudioRecorder needs a named file, and completes it only when it stops.
constexpr std::string_view record_command =
    R"(d=$(mktemp -d) || exit; trap 'rm -r "$d"' EXIT; osascript -l JavaScript -e '
ObjC.import("AVFoundation");
function run(path) {
  const r = $.AVAudioRecorder.alloc.initWithURLSettingsError($.NSURL.fileURLWithPath(path[0]),
    $({AVFormatIDKey: 0x61616320, AVSampleRateKey: 16000, AVNumberOfChannelsKey: 1}), null);
  if (!r.record) throw 0;
  $.NSFileHandle.fileHandleWithStandardInput.readDataOfLength(1);
  r.stop;
}' "$d/a.m4a" >&2 && cat "$d/a.m4a")";
constexpr std::string_view body_start =
    "--microcodex-6e0c1d5b9f3a4827\r\nContent-Disposition: form-data; name=\"file\"; "
    "filename=\"audio.m4a\"\r\nContent-Type: audio/mp4\r\n\r\n";
#else
// The recorders write raw samples: a WAV header needs a length they do not know
// yet. They deliver sound in chunks, so these are kept short, and the recorder gets
// a moment to write the last one.
constexpr std::string_view record_command =
    "exec 3<&0;"
    " if command -v parec >&2; then parec --format=s16le --rate=16000 --channels=1 --latency-msec=50 &"
    " elif command -v arecord >&2; then arecord -q -t raw -f S16_LE -r 16000 -c 1 --buffer-time=200000 &"
    " else exit; fi;"
    " p=$!; { read _; sleep .2; kill $p; } <&3 & wait $p; kill $!";
// Ends with the header of a WAV file: 16 kHz, mono, 16 bits. Its two lengths
// are filled in later.
constexpr std::string_view body_start =
    "--microcodex-6e0c1d5b9f3a4827\r\nContent-Disposition: form-data; name=\"file\"; "
    "filename=\"audio.wav\"\r\nContent-Type: audio/wav\r\n\r\n"
    "RIFF\0\0\0\0WAVEfmt \x10\0\0\0\1\0\1\0\x80\x3e\0\0\0\x7d\0\0\2\0\x10\0data\0\0\0\0"sv;
#endif
constexpr std::string_view body_end = "\r\n--microcodex-6e0c1d5b9f3a4827--\r\n";

// The multipart form with the recording, or nothing when there is none.
std::string requestBody(std::FILE* audio) {
    if (audio == nullptr) return {};
    const std::size_t size = std::min(io::File::borrow(fileno(audio)).size().value_or(0), maximum_audio_bytes);
    if (size == 0) return {};
    std::string body;
    // One allocation: this is the largest one the session makes.
    body.reserve(body_start.size() + size + body_end.size());
    body = body_start;
    body.resize(body_start.size() + size);
    if (std::fseek(audio, 0, SEEK_SET) != 0 || std::fread(&body[body_start.size()], 1, size, audio) != size) return {};
#ifndef __APPLE__
    // Every supported processor is little-endian, as WAV is.
    const std::array<std::uint32_t, 2> lengths{static_cast<std::uint32_t>(size + 36), static_cast<std::uint32_t>(size)};
    std::memcpy(&body[body_start.size() - 40], lengths.data(), sizeof lengths[0]);
    std::memcpy(&body[body_start.size() - 4], &lengths[1], sizeof lengths[1]);
#endif
    body += body_end;
    return body;
}

}  // namespace

Dictation::Dictation(std::string responses_endpoint, OAuthCredentials credentials)
    : endpoint_(std::move(responses_endpoint)), credentials_(std::move(credentials)), audio_(std::tmpfile()) {
    // From .../backend-api/codex/responses to .../backend-api/transcribe.
    for (const std::string_view part : {"/responses"sv, "/codex"sv}) {
        if (endpoint_.ends_with(part)) endpoint_.resize(endpoint_.size() - part.size());
    }
    endpoint_ += "/transcribe";
    if (audio_ == nullptr) return;
    const std::string command =
        concat({"exec 2>/dev/null >/dev/fd/", std::to_string(fileno(audio_)), "; ", record_command});
    // NOLINTNEXTLINE(cert-env33-c): runs a fixed command, never user input.
    recorder_ = popen(command.c_str(), "w");
    // Only the recorder inherits these. A command that the agent starts would
    // keep the recording on disk, and the recorder running if the UI crashed.
    for (std::FILE* file : {audio_, recorder_}) {
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): POSIX fcntl is variadic.
        if (file != nullptr) static_cast<void>(fcntl(fileno(file), F_SETFD, FD_CLOEXEC));
    }
}

Dictation::~Dictation() {
    finish();
    worker_.request_stop();
    worker_.join();
    // NOLINTNEXTLINE(cppcoreguidelines-owning-memory): the constructor opened it.
    if (audio_ != nullptr) static_cast<void>(std::fclose(audio_));
}

void Dictation::finish() {
    if (!recording()) return;
    worker_ = std::jthread([this](const std::stop_token& stop) {
        result_ = transcribe(stop);
        done_ = true;
    });
}

bool Dictation::done() {
    if (done_) return true;
    if (recording()) {
        // Linux reports a pipe that nobody reads any more as POLLERR, and macOS
        // as POLLHUP, but only when some event is asked for.
        pollfd input{.fd = recorder_ != nullptr ? fileno(recorder_) : -1, .events = POLLOUT | POLLHUP, .revents = 0};
        poll(&input, 1, 0);
        if (recorder_ == nullptr || (input.revents & (POLLERR | POLLHUP)) != 0 ||
            std::chrono::steady_clock::now() - started_at_ > longest_recording) {
            finish();
        }
    }
    return false;
}

// Runs on the worker thread.
std::expected<std::string, std::string> Dictation::transcribe(const std::stop_token& stop) {
    if (recorder_ != nullptr) {
        // The recorder may be gone, which must not kill the UI.
#ifdef __APPLE__
        // The signal goes to the whole process, so blocking it here is no help.
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): POSIX fcntl is variadic.
        static_cast<void>(fcntl(fileno(recorder_), F_SETNOSIGPIPE, 1));
#else
        sigset_t broken_pipe;
        sigemptyset(&broken_pipe);
        sigaddset(&broken_pipe, SIGPIPE);
        pthread_sigmask(SIG_BLOCK, &broken_pipe, nullptr);
#endif
        // Closing the pipe is not enough: a command that the agent started just
        // before the pipe was marked close-on-exec has inherited it.
        static_cast<void>(std::fputc('\n', recorder_));
        pclose(recorder_);
    }
    if (stop.stop_requested()) return {};
    const std::string body = requestBody(audio_);
    if (body.empty()) {
        return std::unexpected(
            "Nothing was recorded. Dictation needs a microphone the terminal may use and, on Linux, parec or arecord.");
    }

    if (credentials_.access_token.empty()) {
        TRY(saved, loadOAuthCredentials());
        if (!saved) return std::unexpected("Not logged in");
        credentials_ = std::move(*saved);
    }
    for (bool renewed = false;; renewed = true) {
        const std::array headers{
            "Authorization: Bearer " + credentials_.access_token,
            "ChatGPT-Account-ID: " + credentials_.account_id,
            std::string("originator: codex_cli_rs"),
            std::string("Content-Type: multipart/form-data; boundary=microcodex-6e0c1d5b9f3a4827"),
        };
        const auto response = performHttpRequest({
            .method = HttpMethod::Post,
            .url = endpoint_,
            .headers = headers,
            .body = body,
            .idle_timeout_seconds = 60,
            .total_timeout_seconds = 0,
            .maximum_response_bytes = std::size_t{64} * 1024,
            .stop_token = stop,
        });
        if (!response) return std::unexpected("Could not transcribe the recording: " + response.error().message);
        if (response->status == 401 && !renewed && renewAccessToken(credentials_.access_token, credentials_.account_id))
            continue;
        const auto text = json::stringAt(response->body, {"text"});
        if (!response->succeeded() || !text) {
            return std::unexpected("Could not transcribe the recording: HTTP " + std::to_string(response->status));
        }
        return std::string(trim(*text));
    }
}

}  // namespace microcodex

MICROCODEX_SIZE_END
