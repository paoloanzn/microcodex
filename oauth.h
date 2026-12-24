// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <chrono>
#include <cstdint>
#include <expected>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

#include "model-catalog.h"

namespace microcodex {

struct AgentConfig;

// The provider travels with the credentials so storage and refresh cannot
// silently select another account's file. Only OpenAI requires an ID token.
struct OAuthCredentials {
    Provider provider = Provider::OpenAI;
    std::string access_token;
    std::string account_id;
    std::string id_token;
    std::string refresh_token;
};

struct OAuthOptions {
    Provider provider = Provider::OpenAI;
    std::string issuer = "https://auth.openai.com";
    std::string client_id = "app_EMoamEEZ73f0CkXaXp7hrann";
    std::string originator = "codex_cli_rs";

    // These are the localhost redirect ports registered for the Codex OAuth
    // client. Port 1457 is tried only when 1455 is already occupied.
    std::uint16_t callback_port = 1455;
    std::uint16_t fallback_callback_port = 1457;
    long token_request_timeout_seconds = 30;
};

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

OAuthOptions oauthOptions(Provider provider);

// Optional Claude installation metadata, never written to the credential file.
std::string claudeIdentity(std::string_view account_id);

// auth.json under CODEX_HOME or anthropic.json under CLAUDE_CONFIG_DIR.
// A missing file is a normal logged-out state.
std::expected<std::optional<OAuthCredentials>, std::string> loadOAuthCredentials(Provider provider);

// Saves the selected provider's credentials atomically with owner-only permissions.
std::expected<void, std::string> saveOAuthCredentials(const OAuthCredentials& credentials);

// Replaces an access token the server refused, in `config` and on disk.
// Processes that share the file take turns, so only the first one asks the provider
// for a new token and the others read it from the file.
std::expected<void, std::string> renewAccessToken(AgentConfig& config);

// Returns true when a credentials file was deleted and false when the user
// was already logged out.
std::expected<bool, std::string> logoutOAuth(Provider provider);

// Copies the OAuth fields consumed by Agent into an existing config.
void applyOAuthCredentials(AgentConfig& config, const OAuthCredentials& credentials);

}  // namespace microcodex
