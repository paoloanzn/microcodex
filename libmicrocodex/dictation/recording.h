// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <atomic>
#include <chrono>
#include <cstdio>
#include <expected>
#include <stop_token>
#include <string>
#include <thread>
#include <utility>

#include "libmicrocodex/login/saved_credentials.h"

namespace microcodex {

// One recording from the microphone and its transcription by the ChatGPT
// backend. Destroying it discards both. All calls come from one thread.
class Dictation {
public:
    // Starts recording. `responses_endpoint` is CodexApiConfig::endpoint. Without
    // an access token it uses the saved login.
    Dictation(std::string responses_endpoint, OAuthCredentials credentials);
    ~Dictation();
    Dictation(const Dictation&) = delete;
    Dictation& operator=(const Dictation&) = delete;
    Dictation(Dictation&&) = delete;
    Dictation& operator=(Dictation&&) = delete;

    [[nodiscard]] bool recording() const { return !worker_.joinable(); }
    // Ends the recording and starts transcribing it.
    void finish();
    // Whether there is a result. Also finishes a recording that is too long or
    // whose recorder ended, so the main loop calls this over and over.
    bool done();
    // The transcript or an error, once done.
    std::expected<std::string, std::string> result() { return std::move(result_); }

private:
    std::expected<std::string, std::string> transcribe(const std::stop_token& stop);

    std::string endpoint_;
    OAuthCredentials credentials_;
    std::chrono::steady_clock::time_point started_at_ = std::chrono::steady_clock::now();
    // An unnamed file, so no recording is left behind.
    std::FILE* audio_;
    // The shell that records into it until it reads a line or the end of its input.
    std::FILE* recorder_ = nullptr;
    // Written by the worker, and read once it is done.
    std::expected<std::string, std::string> result_;
    std::atomic<bool> done_ = false;
    std::jthread worker_;
};

}  // namespace microcodex
