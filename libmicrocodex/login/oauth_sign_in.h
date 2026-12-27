// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <chrono>
#include <cstdint>
#include <expected>
#include <memory>
#include <optional>
#include <string>

#include "libmicrocodex/login/saved_credentials.h"

namespace microcodex {

// Plain state for a device login. Unlike OAuthLogin, this owns no socket or
// other resource: the OpenAI auth service receives the browser callback.
struct OAuthDeviceCode {
    std::string verification_url;
    std::string user_code;
    std::string device_auth_id;
    std::chrono::seconds interval;
    OAuthOptions options;
};

std::expected<OAuthDeviceCode, std::string> startOAuthDeviceLogin(OAuthOptions requested = {});
std::expected<OAuthCredentials, std::string> finishOAuthDeviceLogin(
    const OAuthDeviceCode& login, std::chrono::seconds timeout = std::chrono::minutes(15));

// Owns the short-lived localhost callback listener and the PKCE secrets for
// one login attempt. The object is move-only so those values cannot be
// copied accidentally.
class OAuthLogin {
public:
    // Binds the callback listener before constructing the URL, so the
    // browser can be opened as soon as this routine returns.
    static std::expected<OAuthLogin, std::string> start(OAuthOptions requested = {});

    OAuthLogin(OAuthLogin&&) noexcept;
    OAuthLogin& operator=(OAuthLogin&&) noexcept;
    OAuthLogin(const OAuthLogin&) = delete;
    OAuthLogin& operator=(const OAuthLogin&) = delete;
    ~OAuthLogin();

    [[nodiscard]] const std::string& authorizationUrl() const;
    [[nodiscard]] std::uint16_t callbackPort() const;

    // Waits for the browser callback, validates it, and exchanges its code
    // for tokens. This may be called only once for a login attempt.
    std::expected<OAuthCredentials, std::string> finish(std::chrono::seconds timeout = std::chrono::minutes(5));

    // Stops a pending login. This is also done automatically by the
    // destructor.
    void cancel();

private:
    struct Impl;
    explicit OAuthLogin(std::unique_ptr<Impl> implementation);
    // Answers one browser request. Returns nothing while the login should keep
    // waiting, or the final result once a callback ends it.
    std::optional<std::expected<OAuthCredentials, std::string>> handleCallback(
        int connection, std::chrono::steady_clock::time_point deadline);
    std::unique_ptr<Impl> implementation_;
};

}  // namespace microcodex
