// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <string_view>

#include "libmicrocodex/http.h"

namespace microcodex {

// The complete token set returned by OpenAI. The access token and account
// ID are the two values needed by CodexApi; the other tokens are retained
// so a later session can refresh the access token without asking the user
// to log in.
struct OAuthCredentials {
    std::string access_token;
    std::string account_id;
    std::string id_token;
    std::string refresh_token;
};

struct OAuthOptions {
    std::string issuer = "https://auth.openai.com";
    std::string client_id = "app_EMoamEEZ73f0CkXaXp7hrann";
    std::string originator = "codex_cli_rs";

    // These are the localhost redirect ports registered for the Codex OAuth
    // client. Port 1457 is tried only when 1455 is already occupied.
    std::uint16_t callback_port = 1455;
    std::uint16_t fallback_callback_port = 1457;
    long token_request_timeout_seconds = 30;
};

// The credentials are kept in CODEX_HOME/auth.json when CODEX_HOME is set,
// otherwise in ~/.codex/auth.json. This is intentionally compatible with the
// credential file used by Codex.

// A missing file is a normal logged-out state and returns an empty optional.
std::expected<std::optional<OAuthCredentials>, std::string> loadOAuthCredentials();

// Saves the Codex-compatible auth.json atomically with owner-only permissions.
std::expected<void, std::string> saveOAuthCredentials(const OAuthCredentials& credentials);

// Replaces an access token the server refused, here and in auth.json, which must
// still hold a login of the same account.
// Processes that share the file take turns, so only the first one asks OpenAI
// for a new token and the others read it from the file.
std::expected<void, std::string> renewAccessToken(std::string& access_token, std::string_view account_id);

// Returns true when a credentials file was deleted and false when the user
// was already logged out.
std::expected<bool, std::string> logoutOAuth();

// --- Requests to the issuer --------------------------------------------------

// The content type of a request to the auth service: the initial code exchange
// is form encoded, while everything else follows Codex and sends JSON.
inline constexpr std::string_view form_content = "Content-Type: application/x-www-form-urlencoded";
inline constexpr std::string_view json_content = "Content-Type: application/json";

struct Post {
    std::string_view path;
    std::string_view content_type;
    std::string_view body;
};

// Sends one request to the issuer. A response with any status is a success.
std::expected<HttpResponse, std::string> postToIssuer(const OAuthOptions& options, const Post& request);
// The documented error fields only: a successful token response or an arbitrary
// body may contain credentials.
std::string tokenEndpointError(const HttpResponse& response);
// The three tokens of a new login or a credentials file, without the account
// ID. Nothing when one of them is missing.
std::optional<OAuthCredentials> readTokens(std::string_view object);
bool hasEveryToken(const OAuthCredentials& credentials);
// Text from the kernel's random source, for secrets and unique names.
std::string randomBase64Url(std::size_t byte_count);

}  // namespace microcodex
