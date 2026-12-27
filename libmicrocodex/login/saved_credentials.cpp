// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#include "libmicrocodex/login/saved_credentials.h"

#include <fcntl.h>
#include <sys/file.h>
#include <sys/random.h>
#include <sys/types.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <expected>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

#include "libmicrocodex/codex_home.h"
#include "libmicrocodex/error_return.h"
#include "libmicrocodex/files_and_output.h"
#include "libmicrocodex/http.h"
#include "libmicrocodex/join_and_trim.h"
#include "libmicrocodex/json.h"
#include "libmicrocodex/size_optimization.h"
#include "libmicrocodex/text_encoding.h"

MICROCODEX_SIZE_BEGIN

namespace microcodex {

namespace {

constexpr std::size_t maximum_token_response_size = std::size_t{1024} * 1024;

}  // namespace

std::string randomBase64Url(const std::size_t byte_count) {
    std::string bytes(byte_count, '\0');
    // getentropy reads the kernel's random source on Linux (glibc and musl)
    // and macOS, at most 256 bytes per call.
    constexpr std::size_t maximum_entropy_bytes = 256;
    for (std::size_t done = 0; done < bytes.size();) {
        const std::size_t chunk = std::min(bytes.size() - done, maximum_entropy_bytes);
        if (::getentropy(&bytes[done], chunk) != 0) std::abort();  // no safe fallback for a PKCE secret
        done += chunk;
    }
    return base64Encode(bytes, base64_url);
}

std::expected<HttpResponse, std::string> postToIssuer(const OAuthOptions& options, const Post& request) {
    // Enforces the size cap with its own message; the transport keeps a
    // bounded copy of the body for the caller.
    const auto check_size = [](const std::string_view data, void* user_data) -> std::expected<void, std::string> {
        auto& received = *static_cast<std::size_t*>(user_data);
        received += data.size();
        if (received > maximum_token_response_size) return std::unexpected("too large");
        return {};
    };
    const std::string url = concat({options.issuer, request.path});
    const std::array headers{std::string(request.content_type)};
    std::size_t received = 0;
    auto response = performHttpRequest(
        {
            .method = HttpMethod::Post,
            .url = url,
            .headers = headers,
            .body = request.body,
            .idle_timeout_seconds = options.token_request_timeout_seconds,
            .total_timeout_seconds = options.token_request_timeout_seconds,
            .maximum_response_bytes = maximum_token_response_size,
            .stop_token = {},
        },
        check_size, nullptr, &received);
    if (response) return std::move(*response);
    if (received > maximum_token_response_size) return std::unexpected("OAuth token response is too large");
    return std::unexpected("OAuth token request failed: " + response.error().message);
}

std::string tokenEndpointError(const HttpResponse& response) {
    std::string message = "OAuth token endpoint returned HTTP " + std::to_string(response.status);
    std::optional<std::string> reason = json::stringAt(response.body, {"error_description"});
    if (!reason) reason = json::stringAt(response.body, {"error"});
    if (reason) message += ": " + *reason;
    return message;
}

std::optional<OAuthCredentials> readTokens(const std::string_view object) {
    json::Reader reader(object);
    OAuthCredentials tokens{.access_token = reader.string("access_token"),
                            .account_id = {},
                            .id_token = reader.string("id_token"),
                            .refresh_token = reader.string("refresh_token")};
    if (reader.failed()) return std::nullopt;
    return tokens;
}

bool hasEveryToken(const OAuthCredentials& credentials) {
    return !credentials.access_token.empty() && !credentials.id_token.empty() && !credentials.refresh_token.empty();
}

namespace {

// Refresh responses may omit a token or explicitly return JSON null. Treat
// both forms as "keep the previous token" while rejecting other JSON types.
std::expected<std::optional<std::string>, std::string> optionalStringOrNull(const std::string_view object,
                                                                            const std::string_view name) {
    TRY(member, json::findJsonMember(object, name));
    if (!member || *member == "null") return std::nullopt;
    auto value = json::string(*member);
    if (!value) return std::unexpected(concat({"JSON member '", name, "' is not a string or null"}));
    return std::move(*value);
}

std::expected<void, std::string> validateCredentials(const OAuthCredentials& credentials) {
    if (hasEveryToken(credentials)) return {};
    return std::unexpected("OAuth access token, ID token, and refresh token cannot be empty");
}

// Match Codex's path resolution so both programs can consume the same
// auth.json when the user opts into CODEX_HOME.
std::expected<std::filesystem::path, std::string> credentialsPath() {
    const std::filesystem::path home = codexHomeDirectory();
    if (home.empty()) return std::unexpected("Cannot find OAuth credentials path: HOME is not set");
    return home / "auth.json";
}

std::string utcTimestamp() {
    const std::time_t now = std::time(nullptr);
    std::tm utc{};
    if (gmtime_r(&now, &utc) == nullptr) {
        return {};
    }
    std::array<char, 32> text{};
    if (std::strftime(text.data(), text.size(), "%Y-%m-%dT%H:%M:%SZ", &utc) == 0) {
        return {};
    }
    return text.data();
}

// Write beside the final file, fsync it, then rename it into place. Because
// rename is atomic on one filesystem, a crash can leave either the old or
// new auth.json but never a half-written credential file. O_EXCL plus 0600
// also prevents following a pre-created temporary-file symlink.
std::expected<void, std::string> writeFileAtomically(const std::filesystem::path& path,
                                                     const std::string_view contents) {
    std::error_code filesystem_error;
    const std::filesystem::path parent = path.has_parent_path() ? path.parent_path() : ".";
    const bool created = std::filesystem::create_directories(parent, filesystem_error);
    if (filesystem_error) {
        return std::unexpected("Could not create OAuth credentials directory: " + filesystem_error.message());
    }
    if (created) {
        std::filesystem::permissions(parent, std::filesystem::perms::owner_all, std::filesystem::perm_options::replace,
                                     filesystem_error);
        if (filesystem_error) {
            return std::unexpected("Could not protect OAuth credentials directory: " + filesystem_error.message());
        }
    }

    std::string temporary;
    io::File file;
    for (int attempt = 0; !file; ++attempt) {
        if (attempt == 10) return std::unexpected("Could not choose a temporary credentials filename");
        temporary = concat({path.native(), ".tmp.", randomBase64Url(9)});
        file = io::File(temporary, O_WRONLY | O_CREAT | O_EXCL, 0600);
        if (!file && errno != EEXIST) {
            return std::unexpected(io::systemError("Could not create temporary credentials file"));
        }
    }

    const auto fail = [&temporary](const std::string_view operation) {
        std::string error = io::systemError(operation);
        ::unlink(temporary.c_str());
        return std::unexpected(std::move(error));
    };
    if (!io::writeAll(file.get(), contents)) return fail("Could not write OAuth credentials");
    if (::fsync(file.get()) < 0) return fail("Could not flush OAuth credentials");
    file = io::File();
    if (::rename(temporary.c_str(), path.c_str()) < 0) return fail("Could not install OAuth credentials file");
    return {};
}

// auth.json should be tiny. Bound reads even when the file changes after
// fstat(), so a corrupted or hostile file cannot allocate unlimited memory.
std::expected<std::optional<std::string>, std::string> readSmallFile(const std::filesystem::path& path) {
    const io::File file(path.string());
    if (!file) {
        if (errno == ENOENT) return std::nullopt;
        return std::unexpected(io::systemError("Could not open OAuth credentials"));
    }
    const std::optional<std::uint64_t> size = file.size();
    if (!size) return std::unexpected(io::systemError("Could not inspect OAuth credentials"));

    std::string contents;
    contents.reserve(static_cast<std::size_t>(std::min<std::uint64_t>(*size, maximum_token_response_size)));
    std::array<char, 4096> buffer{};
    for (;;) {
        const ssize_t count = ::read(file.get(), buffer.data(), buffer.size());
        if (count == 0) return contents;
        if (count < 0) {
            if (errno == EINTR) continue;
            return std::unexpected(io::systemError("Could not read OAuth credentials"));
        }
        contents.append(buffer.data(), static_cast<std::size_t>(count));
        if (contents.size() > maximum_token_response_size) {
            return std::unexpected("OAuth credentials file is too large");
        }
    }
}

}  // namespace

std::expected<std::optional<OAuthCredentials>, std::string> loadOAuthCredentials() {
    TRY(path, credentialsPath());
    TRY(contents, readSmallFile(path));
    if (!contents) return std::nullopt;

    // Ignore unrelated Codex fields and read only the token object this API
    // owns. That keeps the loader compatible as auth.json grows new fields.
    const auto tokens = json::findJsonMember(*contents, "tokens");
    if (!tokens) return std::unexpected("Could not parse OAuth credentials: " + tokens.error());
    const std::optional<std::string_view>& token_set = *tokens;
    if (!token_set) return std::unexpected("OAuth credentials file has no token set");

    std::optional<OAuthCredentials> credentials = readTokens(*token_set);
    if (!credentials) return std::unexpected("OAuth credentials file has an incomplete token set");
    auto account = optionalStringOrNull(*token_set, "account_id");
    if (!account) return std::unexpected("Could not parse OAuth credentials account ID: " + account.error());
    credentials->account_id = std::move(*account).value_or(std::string{});
    TRY_VOID(validateCredentials(*credentials));
    return credentials;
}

std::expected<void, std::string> saveOAuthCredentials(const OAuthCredentials& credentials) {
    TRY(path, credentialsPath());
    TRY_VOID(validateCredentials(credentials));

    // Preserve Codex's auth.json shape rather than inventing a second
    // credential format. account_id is nullable in the upstream schema.
    std::string contents;
    json::append(contents, R"({
  "auth_mode": "chatgpt",
  "OPENAI_API_KEY": null,
  "tokens": {
    "id_token": $,
    "access_token": $,
    "refresh_token": $,
    "account_id": $
  },
  "last_refresh": $
}
)",
                 credentials.id_token, credentials.access_token, credentials.refresh_token,
                 json::NullIfEmpty{credentials.account_id}, utcTimestamp());
    return writeFileAtomically(path, contents);
}

std::expected<void, std::string> renewAccessToken(std::string& access_token, const std::string_view account_id) {
    TRY(path, credentialsPath());
    // The lock file Codex uses for the same purpose. It is never deleted.
    const io::File lock(path.string().replace(path.native().size() - 4, 4, "lock"), O_RDWR | O_CREAT, 0600);
    if (!lock || ::flock(lock.get(), LOCK_EX) != 0) return std::unexpected(io::systemError("Could not lock auth.json"));

    // Edit the file's text, so that everything else in it stays as it is.
    std::string contents = io::readAll(path.string()).value_or("");
    // Never send this conversation to an account the user switched to.
    const auto saved = [&contents](const std::string_view key) {
        return json::stringAt(contents, {"tokens", key}).value_or("");
    };
    if (saved("account_id") != account_id) return std::unexpected("auth.json has another account");
    if (saved("access_token") == access_token) {
        OAuthOptions options;
        // For the test suite, like MICROCODEX_API_ENDPOINT.
        if (const auto issuer = io::environmentValue("MICROCODEX_OAUTH_ISSUER"); !issuer.empty()) {
            options.issuer = issuer;
        }
        // Not interruptible: OpenAI may already have replaced the refresh
        // token, and a lost answer would end the login.
        TRY(response, postToIssuer(options, {.path = "/oauth/token",
                                             .content_type = json_content,
                                             .body = json::object(
                                                 R"({"client_id":$,"grant_type":"refresh_token","refresh_token":$})",
                                                 options.client_id, saved("refresh_token"))}));
        if (!response.succeeded()) return std::unexpected(tokenEndpointError(response));
        // `value` is a JSON string, as is what it replaces.
        const auto replace = [&contents](const std::optional<std::string_view> old, const std::string_view value) {
            const std::string_view all = contents;
            if (!old || !value.starts_with('"') || value.size() == 2) return;
            const auto start = static_cast<std::size_t>(old->data() - all.data());
            contents.replace(start, old->size(), value);
        };
        // OpenAI can replace any subset of the tokens; the others are missing, null or empty.
        for (const std::string_view key : {"access_token", "id_token", "refresh_token"}) {
            replace(json::valueAt(contents, {"tokens", key}), json::valueAt(response.body, {key}).value_or(""));
        }
        replace(json::valueAt(contents, {"last_refresh"}), concat({"\"", utcTimestamp(), "\""}));
        if (saved("access_token") == access_token) return std::unexpected("OpenAI sent no new access token");
        TRY_VOID(writeFileAtomically(path, contents));
    }
    access_token = saved("access_token");
    return {};
}

// unlink() removes only a file or symlink; unlike filesystem::remove it will
// never delete an empty directory accidentally passed as the auth path.
std::expected<bool, std::string> logoutOAuth() {
    TRY(path, credentialsPath());
    if (::unlink(path.c_str()) == 0) return true;
    if (errno == ENOENT) return false;
    return std::unexpected(io::systemError("Could not delete OAuth credentials"));
}

}  // namespace microcodex

MICROCODEX_SIZE_END
