// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#include "oauth.h"

#include <bearssl_hash.h>

#include <arpa/inet.h>  // IWYU pragma: keep
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/file.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <expected>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>

#include "api.h"
#include "concat.h"
#include "http.h"
#include "io.h"
#include "json.h"
#include "model-catalog.h"
#include "size-policy.h"
#include "skills.h"

MICROCODEX_SIZE_BEGIN

namespace microcodex {

namespace {

using Clock = std::chrono::steady_clock;

constexpr std::size_t maximum_http_header_size = std::size_t{32} * 1024;
constexpr std::size_t maximum_token_response_size = std::size_t{1024} * 1024;

bool containsNewline(const std::string_view value) { return value.find_first_of("\r\n") != std::string_view::npos; }

// JWTs use the URL-safe Base64 alphabet, usually without '=' padding.
std::expected<std::string, std::string> base64UrlDecode(std::string_view encoded) {
    encoded = trimEnd(encoded, "=");
    if (encoded.size() % 4 == 1) return std::unexpected("Invalid base64url length");

    std::string decoded;
    decoded.reserve(encoded.size() * 3 / 4);
    std::uint32_t accumulator = 0;
    unsigned available_bits = 0;
    for (const char character : encoded) {
        const std::size_t digit = base64_url.alphabet.find(character);
        if (digit == std::string_view::npos) return std::unexpected("Invalid base64url character");
        accumulator = (accumulator << 6U) | static_cast<std::uint32_t>(digit);
        available_bits += 6;
        if (available_bits >= 8) {
            available_bits -= 8;
            decoded += static_cast<char>((accumulator >> available_bits) & 0xffU);
        }
    }
    // A canonical base64url value has zeroes in bits which only served as
    // padding.
    if ((accumulator & ((1U << available_bits) - 1U)) != 0) return std::unexpected("Invalid base64url padding bits");
    return decoded;
}

// Generates the high-entropy PKCE verifier and anti-CSRF state value.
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

std::array<char, br_sha256_SIZE> sha256(const std::string_view value) {
    std::array<char, br_sha256_SIZE> digest{};
    br_sha256_context context{};
    br_sha256_init(&context);
    br_sha256_update(&context, value.data(), value.size());
    br_sha256_out(&context, digest.data());
    return digest;
}

// RFC 7636 defines an S256 challenge as BASE64URL(SHA256(verifier)).
std::string sha256Base64Url(const std::string_view value) {
    const auto digest = sha256(value);
    return base64Encode({digest.data(), digest.size()}, base64_url);
}

// OAuth query strings and form bodies both need RFC 3986 percent encoding.
// Spaces deliberately become %20; the authorization server accepts this in
// application/x-www-form-urlencoded bodies as well as in URLs.
std::string percentEncode(const std::string_view value) {
    constexpr std::string_view hex = "0123456789ABCDEF";
    std::string encoded;
    encoded.reserve(value.size());
    for (const char byte : value) {
        const auto character = static_cast<unsigned char>(byte);
        if ((character >= 'a' && character <= 'z') || (character >= 'A' && character <= 'Z') ||
            (character >= '0' && character <= '9') || character == '-' || character == '.' || character == '_' ||
            character == '~') {
            encoded += static_cast<char>(character);
        } else {
            encoded += '%';
            encoded += hex[character >> 4];
            encoded += hex[character & 0x0f];
        }
    }
    return encoded;
}

std::expected<std::string, std::string> percentDecode(const std::string_view encoded) {
    std::string decoded;
    decoded.reserve(encoded.size());
    for (std::size_t position = 0; position < encoded.size(); ++position) {
        if (encoded[position] == '+') {
            decoded += ' ';
            continue;
        }
        if (encoded[position] != '%') {
            decoded += encoded[position];
            continue;
        }
        if (encoded.size() - position < 3) {
            return std::unexpected("Incomplete percent escape in OAuth callback");
        }
        const int high = hexDigit(encoded[position + 1]);
        const int low = hexDigit(encoded[position + 2]);
        if (high < 0 || low < 0) {
            return std::unexpected("Invalid percent escape in OAuth callback");
        }
        decoded += static_cast<char>((high << 4) | low);
        position += 2;
    }
    return decoded;
}

using QueryParameters = std::map<std::string, std::string>;

// Decode the callback query once and reject duplicate keys. Rejecting
// duplicates avoids ambiguous state/code values being interpreted
// differently by this client and an intermediary.
std::expected<QueryParameters, std::string> parseQuery(std::string_view query) {
    QueryParameters parameters;
    while (!query.empty()) {
        const std::string_view pair = query.substr(0, query.find('&'));
        query.remove_prefix(std::min(pair.size() + 1, query.size()));
        const std::size_t equals = std::min(pair.find('='), pair.size());
        TRY(key, percentDecode(pair.substr(0, equals)));
        TRY(value, percentDecode(pair.substr(std::min(equals + 1, pair.size()))));
        if (!parameters.emplace(std::move(key), std::move(value)).second) {
            return std::unexpected("Duplicate parameter in OAuth callback");
        }
    }
    return parameters;
}

// State is a secret nonce. Avoid returning early at the first differing byte.
bool constantTimeEqual(const std::string_view left, const std::string_view right) {
    if (left.size() != right.size()) {
        return false;
    }
    unsigned char difference = 0;
    for (std::size_t position = 0; position < left.size(); ++position) {
        difference |= static_cast<unsigned char>(left[position] ^ right[position]);
    }
    return difference == 0;
}

struct SocketError {
    std::string message;
    int error_number;
};

struct BoundListener {
    io::File socket;
    std::uint16_t port;
};

// Bind only to loopback: authorization codes must never be exposed on a LAN
// interface. Port zero is supported for tests; production uses the two
// redirect ports registered for the Codex OAuth client.
std::expected<BoundListener, SocketError> bindListener(const std::uint16_t port) {
    const auto failure = [](const std::string_view operation) {
        const int error = errno;
        return std::unexpected(SocketError{.message = io::systemError(operation, error), .error_number = error});
    };
    io::File listener = io::File::adopt(::socket(AF_INET, SOCK_STREAM, 0));
    if (!listener) return failure("Could not create OAuth listener");

    const int enabled = 1;
    ::setsockopt(listener.get(), SOL_SOCKET, SO_REUSEADDR, &enabled, sizeof(enabled));
#ifdef SO_NOSIGPIPE
    ::setsockopt(listener.get(), SOL_SOCKET, SO_NOSIGPIPE, &enabled, sizeof(enabled));
#endif

    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = htons(port);
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): the sockets API takes sockaddr_in as sockaddr.
    if (::bind(listener.get(), reinterpret_cast<const sockaddr*>(&address), sizeof(address)) < 0) {
        return failure("Could not bind OAuth listener");
    }
    if (::listen(listener.get(), 4) < 0) return failure("Could not listen for OAuth callback");

    socklen_t address_size = sizeof(address);
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): the sockets API takes sockaddr_in as sockaddr.
    if (::getsockname(listener.get(), reinterpret_cast<sockaddr*>(&address), &address_size) < 0) {
        return failure("Could not determine OAuth callback port");
    }
    return BoundListener{.socket = std::move(listener), .port = ntohs(address.sin_port)};
}

// How a wait for the browser says that it ran out of time or failed.
struct WaitErrors {
    std::string_view timed_out;
    std::string_view failed;
};

// Waits until a read or accept will not block. The entire login attempt shares
// one absolute deadline, which an EINTR does not extend.
std::expected<void, std::string> waitReadable(const int descriptor, const Clock::time_point deadline,
                                              const WaitErrors& errors) {
    for (;;) {
        const auto left = std::chrono::ceil<std::chrono::milliseconds>(deadline - Clock::now()).count();
        if (left <= 0) return std::unexpected(std::string(errors.timed_out));
        constexpr decltype(left) longest_poll = 60'000;
        pollfd readable{.fd = descriptor, .events = POLLIN, .revents = 0};
        const int ready = ::poll(&readable, 1, static_cast<int>(std::min(left, longest_poll)));
        if (ready > 0) return {};
        if (ready < 0 && errno != EINTR) return std::unexpected(io::systemError(errors.failed));
    }
}

std::expected<io::File, std::string> acceptBefore(const int listener, const Clock::time_point deadline) {
    for (;;) {
        TRY_VOID(waitReadable(listener, deadline,
                              {.timed_out = "Timed out waiting for the OAuth browser callback",
                               .failed = "Could not wait for OAuth callback"}));
        io::File connection = io::File::adopt(::accept(listener, nullptr, nullptr));
        if (!connection) {
            if (errno == EINTR) continue;
            return std::unexpected(io::systemError("Could not accept OAuth callback"));
        }
#ifdef SO_NOSIGPIPE
        const int enabled = 1;
        ::setsockopt(connection.get(), SOL_SOCKET, SO_NOSIGPIPE, &enabled, sizeof(enabled));
#endif
        return connection;
    }
}

// Read only through the end of the HTTP headers. The callback is a GET with
// no body, and the fixed size limit prevents a local peer from growing memory
// without bound or holding finish() forever.
std::expected<std::string, std::string> readHttpRequest(const int connection, const Clock::time_point deadline) {
    std::string request;
    std::array<char, 4096> buffer{};
    while (!request.contains("\r\n\r\n")) {
        TRY_VOID(waitReadable(connection, deadline,
                              {.timed_out = "Timed out reading the OAuth browser callback",
                               .failed = "Could not wait for OAuth callback data"}));
        const ssize_t received = ::recv(connection, buffer.data(), buffer.size(), 0);
        if (received == 0) return std::unexpected("Browser closed the OAuth callback connection early");
        if (received < 0) {
            if (errno == EINTR) continue;
            return std::unexpected(io::systemError("Could not read OAuth callback"));
        }
        if (request.size() + static_cast<std::size_t>(received) > maximum_http_header_size) {
            return std::unexpected("OAuth callback headers are too large");
        }
        request.append(buffer.data(), static_cast<std::size_t>(received));
    }
    return request;
}

struct HttpRequestLine {
    std::string method;
    std::string target;
};

// We only need method and request-target; a general HTTP parser would add a
// large dependency for a single localhost GET.
std::expected<HttpRequestLine, std::string> parseHttpRequestLine(const std::string_view request) {
    const std::size_t line_end = request.find("\r\n");
    const std::string_view line = request.substr(0, line_end);
    const std::size_t first_space = line.find(' ');
    const std::size_t second_space =
        first_space == std::string_view::npos ? std::string_view::npos : line.find(' ', first_space + 1);
    if (first_space == std::string_view::npos || second_space == std::string_view::npos ||
        line.substr(second_space + 1).find(' ') != std::string_view::npos ||
        !line.substr(second_space + 1).starts_with("HTTP/")) {
        return std::unexpected("Malformed OAuth callback request line");
    }
    return HttpRequestLine{.method = std::string(line.substr(0, first_space)),
                           .target = std::string(line.substr(first_space + 1, second_space - first_space - 1))};
}

// Always close the connection so browser keep-alive cannot leave the login
// waiting on an already-handled request. SIGPIPE is suppressed below because
// browsers are allowed to close the tab before reading our final page.
struct HttpStatus {
    int code;
    std::string_view reason;
};

constexpr HttpStatus http_ok{.code = 200, .reason = "OK"};
constexpr HttpStatus http_bad_request{.code = 400, .reason = "Bad Request"};
constexpr HttpStatus http_not_found{.code = 404, .reason = "Not Found"};
constexpr HttpStatus http_login_failed{.code = 500, .reason = "Login Failed"};

void sendHttpResponse(const int connection, const HttpStatus status, const std::string_view body) {
    constexpr std::string_view headers =
        "\r\nContent-Type: text/plain; charset=utf-8\r\n"
        "Cache-Control: no-store\r\nConnection: close\r\nContent-Length: ";
    const std::string response = concat({"HTTP/1.1 ", std::to_string(status.code), " ", status.reason, headers,
                                         std::to_string(body.size()), "\r\n\r\n", body});

    std::string_view unsent = response;
    while (!unsent.empty()) {
#ifdef MSG_NOSIGNAL
        const ssize_t count = ::send(connection, unsent.data(), unsent.size(), MSG_NOSIGNAL);
#else
        const ssize_t count = ::send(connection, unsent.data(), unsent.size(), 0);
#endif
        if (count < 0 && errno == EINTR) {
            continue;
        }
        if (count <= 0) {
            return;
        }
        unsent.remove_prefix(static_cast<std::size_t>(count));
    }
}

// Reads one request and returns its target when it is a well-formed GET.
// Anything else is answered with 400, and the caller keeps waiting.
std::optional<std::string> readGetTarget(const int connection, const Clock::time_point deadline) {
    auto raw_request = readHttpRequest(connection, deadline);
    if (!raw_request) {
        sendHttpResponse(connection, http_bad_request, raw_request.error());
        return std::nullopt;
    }
    auto request = parseHttpRequestLine(*raw_request);
    if (!request || request->method != "GET") {
        sendHttpResponse(connection, http_bad_request, request ? "OAuth callback must use GET" : request.error());
        return std::nullopt;
    }
    return std::move(request->target);
}

// Returns the failure an authorization callback reports, if it has one.
std::optional<std::string> callbackError(const QueryParameters& parameters) {
    const auto oauth_error = parameters.find("error");
    if (oauth_error == parameters.end()) {
        return std::nullopt;
    }
    const auto description = parameters.find("error_description");
    return description == parameters.end() || description->second.empty()
               ? "OAuth authorization failed: " + oauth_error->second
               : "OAuth authorization failed: " + description->second;
}

// The content type of a request to the auth service: the initial code exchange
// is form encoded, while everything else follows Codex and sends JSON.
constexpr std::string_view form_content = "Content-Type: application/x-www-form-urlencoded";
constexpr std::string_view json_content = "Content-Type: application/json";

struct Post {
    std::string_view path;
    std::string_view content_type;
    std::string_view body;
};

// Sends one request to the issuer. A response with any status is a success.
std::expected<HttpResponse, std::string> send(const OAuthOptions& options, const Post& request) {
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

// Extract only the documented error fields. Never echo a successful token
// response or arbitrary body because those may contain credentials.
std::string tokenEndpointError(const HttpResponse& response) {
    std::string message = "OAuth token endpoint returned HTTP " + std::to_string(response.status);
    std::optional<std::string> reason = json::stringAt(response.body, {"error_description"});
    if (!reason) reason = json::stringAt(response.body, {"error"});
    if (reason) message += ": " + *reason;
    return message;
}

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

// Only OpenAI issues an ID token. Both providers rotate refresh tokens.
std::optional<OAuthCredentials> readTokens(const std::string_view object, const Provider provider) {
    json::Reader reader(object);
    OAuthCredentials tokens{.provider = provider,
                            .access_token = reader.string("access_token"),
                            .refresh_token = reader.string("refresh_token")};
    if (provider == Provider::OpenAI) tokens.id_token = reader.string("id_token");
    if (reader.failed()) return std::nullopt;
    return tokens;
}

bool hasEveryToken(const OAuthCredentials& credentials) {
    return !credentials.access_token.empty() && !credentials.refresh_token.empty() &&
           (credentials.provider == Provider::Anthropic || !credentials.id_token.empty());
}

// The token endpoint authenticates the JWT; this routine only decodes its
// payload to obtain routing metadata for Agent. OpenAI namespaces these
// claims under "https://api.openai.com/auth" rather than at the JWT root.
std::expected<std::string, std::string> accountIdFromIdToken(const std::string_view id_token) {
    const std::size_t first_dot = id_token.find('.');
    const std::size_t second_dot =
        first_dot == std::string_view::npos ? std::string_view::npos : id_token.find('.', first_dot + 1);
    if (first_dot == std::string_view::npos || second_dot == std::string_view::npos ||
        id_token.find('.', second_dot + 1) != std::string_view::npos || first_dot == 0 || second_dot == first_dot + 1 ||
        second_dot + 1 == id_token.size()) {
        return std::unexpected("OAuth token endpoint returned a malformed ID token");
    }

    auto payload = base64UrlDecode(id_token.substr(first_dot + 1, second_dot - first_dot - 1));
    if (!payload) return std::unexpected("Could not decode OAuth ID token: " + payload.error());
    auto auth = json::findJsonMember(*payload, "https://api.openai.com/auth");
    if (!auth) return std::unexpected("Could not parse OAuth ID token: " + auth.error());
    if (!*auth) return std::string{};
    auto account_id = json::jsonStringMember(**auth, "chatgpt_account_id");
    if (!account_id) return std::unexpected("Could not parse OAuth account ID: " + account_id.error());
    return account_id->value_or(std::string{});
}

// Complete RFC 7636: the short-lived browser code is useless without the
// verifier kept inside OAuthLogin. The exact redirect URI must match the one
// sent to /oauth/authorize, including the callback port.
std::expected<OAuthCredentials, std::string> exchangeAuthorizationCode(const OAuthOptions& options,
                                                                       const std::string_view redirect_uri,
                                                                       const std::string_view code_verifier,
                                                                       const std::string_view code,
                                                                       const std::string_view state = {}) {
    const bool anthropic = options.provider == Provider::Anthropic;
    const std::string body =
        anthropic
            ? json::object(
                  R"({"grant_type":"authorization_code","code":$,"redirect_uri":$,"client_id":$,"code_verifier":$,"state":$})",
                  code, redirect_uri, options.client_id, code_verifier, state)
            : concat({"grant_type=authorization_code&code=", percentEncode(code),
                      "&redirect_uri=", percentEncode(redirect_uri), "&client_id=", percentEncode(options.client_id),
                      "&code_verifier=", percentEncode(code_verifier)});
    TRY(response,
        send(options, {.path = "/oauth/token", .content_type = anthropic ? json_content : form_content, .body = body}));
    if (!response.succeeded()) return std::unexpected(tokenEndpointError(response));

    auto credentials = readTokens(response.body, options.provider);
    if (!credentials || !hasEveryToken(*credentials))
        return std::unexpected("OAuth token endpoint returned an incomplete token set");
    if (anthropic) {
        credentials->account_id = json::stringAt(response.body, {"account", "uuid"}).value_or("");
        return std::move(*credentials);
    }
    TRY(account_id, accountIdFromIdToken(credentials->id_token));
    credentials->account_id = std::move(account_id);
    return std::move(*credentials);
}

// Normalizes the issuer and checks the options. Every login starts with this.
std::expected<OAuthOptions, std::string> prepareOptions(OAuthOptions options) {
    std::string& issuer = options.issuer;
    while (issuer.size() > std::string_view("https://").size() && issuer.ends_with('/')) issuer.pop_back();

    if (issuer.empty() || options.client_id.empty() || options.originator.empty()) {
        return std::unexpected("OAuth issuer, client ID, and originator cannot be empty");
    }
    if (containsNewline(issuer) || containsNewline(options.client_id) || containsNewline(options.originator)) {
        return std::unexpected("OAuth options cannot contain a newline");
    }
    if ((!issuer.starts_with("https://") && !issuer.starts_with("http://")) ||
        issuer.find_first_of("?#") != std::string::npos) {
        return std::unexpected("OAuth issuer must be an HTTP(S) origin without query or fragment");
    }
    if (options.token_request_timeout_seconds <= 0) {
        return std::unexpected("OAuth token request timeout must be greater than zero");
    }
    return options;
}

// OpenAI returns the polling interval as a JSON string. Parse the complete
// value and cap it at the lifetime of a device login so a malformed response
// cannot make the CLI sleep for an unreasonable amount of time.
std::expected<std::chrono::seconds, std::string> parsePollingInterval(const std::string_view text) {
    std::chrono::seconds::rep seconds = 0;
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), seconds);
    if (error != std::errc{} || end != text.data() + text.size() || seconds < 0 ||
        seconds > std::chrono::minutes(15).count() * 60) {
        return std::unexpected("Device authorization returned an invalid polling interval");
    }
    return std::chrono::seconds(seconds);
}

std::string_view callbackPath(const Provider provider) {
    return provider == Provider::Anthropic ? "/callback" : "/auth/callback";
}

std::string buildAuthorizationUrl(const OAuthOptions& options, const std::string_view redirect_uri,
                                  const std::string_view code_challenge, const std::string_view state) {
    const bool anthropic = options.provider == Provider::Anthropic;
    const std::string_view scope =
        anthropic ? "org:create_api_key user:profile user:inference user:sessions:claude_code user:mcp_servers "
                    "user:file_upload"
                  : "openid profile email offline_access api.connectors.read api.connectors.invoke";
    // Claude's authorization and token endpoints are on different hosts.
    std::string url = anthropic ? "https://claude.ai/oauth/authorize?code=true&" : options.issuer + "/oauth/authorize?";
    url += concat({"response_type=code&client_id=", percentEncode(options.client_id),
                   "&redirect_uri=", percentEncode(redirect_uri), "&scope=", percentEncode(scope),
                   "&code_challenge=", code_challenge, "&code_challenge_method=S256&state=", state});
    if (!anthropic)
        url += "&id_token_add_organizations=true&codex_cli_simplified_flow=true&originator=" +
               percentEncode(options.originator);
    return url;
}

std::expected<void, std::string> validateCredentials(const OAuthCredentials& credentials) {
    if (hasEveryToken(credentials)) return {};
    return std::unexpected("OAuth access token, ID token, and refresh token cannot be empty");
}

// Share Codex's auth.json. In Claude Code's config directory keep our
// subscription tokens separate from Claude Code's own credential store.
std::expected<std::filesystem::path, std::string> credentialsPath(const Provider provider) {
    const auto home = providerHome(provider);
    if (home.empty()) return std::unexpected("Cannot find OAuth credentials path: HOME is not set");
    return home / (provider == Provider::Anthropic ? "anthropic.json" : "auth.json");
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

std::string sha256Hex(const std::string_view text) {
    std::string hex;
    hex.reserve(std::size_t{2} * br_sha256_SIZE);
    for (const char digit : sha256(text)) {
        const auto byte = static_cast<unsigned char>(digit);
        hex += hex_digits[byte >> 4U];
        hex += hex_digits[byte & 15U];
    }
    return hex;
}

std::string claudeIdentity(const std::string_view account_id) {
    const auto identity = [account_id](const std::string_view device, const std::string_view account) {
        std::string prefix;
        if (!account_id.empty() && account != account_id) return prefix;
        if (device.size() != 64 || device.find_first_not_of(hex_digits) != std::string_view::npos ||
            account.size() != 36)
            return prefix;
        for (std::size_t i = 0; i < account.size(); ++i) {
            const bool dash = i == 8 || i == 13 || i == 18 || i == 23;
            if (dash ? account[i] != '-' : hexDigit(account[i]) < 0) return prefix;
        }
        if (account[14] < '1' || account[14] > '5' || !std::string_view("89abAB").contains(account[19])) return prefix;
        json::append(prefix, R"({"device_id":$,"account_uuid":$)", device, account);
        return prefix;
    };
    auto value =
        identity(io::environmentValue("CLAUDE_CODE_DEVICE_ID"), io::environmentValue("CLAUDE_CODE_ACCOUNT_UUID"));
    if (!value.empty()) return value;
    auto directory = io::environmentValue("CLAUDE_CONFIG_DIR");
    if (directory.empty()) directory = io::environmentValue("HOME");
    if (directory.empty()) return {};
    const auto file = readSmallFile(std::filesystem::path(directory) / ".claude.json");
    if (!file) return {};
    const auto& contents = *file;
    if (!contents) return {};
    return identity(json::stringAt(*contents, {"userID"}).value_or(""),
                    json::stringAt(*contents, {"oauthAccount", "accountUuid"}).value_or(""));
}

OAuthOptions oauthOptions(const Provider provider) {
    OAuthOptions options{.provider = provider};
    if (provider == Provider::Anthropic) {
        options.issuer = "https://platform.claude.com/v1";
        options.client_id = "9d1c250a-e61b-44d9-88ed-5944d1962f5e";
        options.callback_port = 53692;
        options.fallback_callback_port = 0;
    }
    if (const auto issuer = io::environmentValue("MICROCODEX_OAUTH_ISSUER"); !issuer.empty()) options.issuer = issuer;
    return options;
}

// Begin the remote-friendly login flow. The auth service returns a short
// code for the user and an opaque ID for this process; no localhost listener
// or client-generated PKCE state is needed.
std::expected<OAuthDeviceCode, std::string> startOAuthDeviceLogin(OAuthOptions requested) {
    TRY(options, prepareOptions(std::move(requested)));
    TRY(response, send(options, {.path = "/api/accounts/deviceauth/usercode",
                                 .content_type = json_content,
                                 .body = json::object(R"({"client_id":$})", options.client_id)}));
    // Device authorization is feature-gated by the issuer. A 404 here means
    // the flow is unavailable, unlike a 404 from the polling endpoint below.
    if (response.status == 404) {
        return std::unexpected("Device authorization is not enabled for this OAuth issuer");
    }
    if (!response.succeeded()) {
        return std::unexpected("Device authorization request returned HTTP " + std::to_string(response.status));
    }

    // Codex has received both user_code and the older usercode spelling, so
    // accept either while keeping the current spelling in outgoing requests.
    auto device_auth_id = json::stringAt(response.body, {"device_auth_id"});
    auto user_code = json::stringAt(response.body, {"user_code"});
    if (!user_code) user_code = json::stringAt(response.body, {"usercode"});
    const auto interval_text = json::stringAt(response.body, {"interval"});
    if (!device_auth_id || !user_code || !interval_text) {
        return std::unexpected("Device authorization returned an incomplete response");
    }
    TRY(interval, parsePollingInterval(*interval_text));

    return OAuthDeviceCode{.verification_url = options.issuer + "/codex/device",
                           .user_code = std::move(*user_code),
                           .device_auth_id = std::move(*device_auth_id),
                           .interval = interval,
                           .options = std::move(options)};
}

// Wait for the browser-side authorization, then feed the returned code and
// verifier into the same token exchange used by localhost browser login.
std::expected<OAuthCredentials, std::string> finishOAuthDeviceLogin(const OAuthDeviceCode& login,
                                                                    const std::chrono::seconds timeout) {
    if (timeout <= std::chrono::seconds::zero()) {
        return std::unexpected("Device authorization timeout must be greater than zero");
    }
    TRY(options, prepareOptions(login.options));
    const std::string body =
        json::object(R"({"device_auth_id":$,"user_code":$})", login.device_auth_id, login.user_code);

    const auto deadline = Clock::now() + timeout;
    while (Clock::now() < deadline) {
        TRY(response,
            send(options, {.path = "/api/accounts/deviceauth/token", .content_type = json_content, .body = body}));
        // OpenAI uses both 403 and 404 to mean that the user has not finished
        // in the browser yet. Respect the advertised interval, but never
        // sleep past the one absolute deadline shared by all poll attempts.
        if (response.status == 403 || response.status == 404) {
            const auto now = Clock::now();
            if (now >= deadline) break;
            const auto remaining = std::chrono::duration_cast<std::chrono::seconds>(deadline - now);
            std::this_thread::sleep_for(std::min(login.interval, remaining));
            continue;
        }
        if (!response.succeeded()) {
            return std::unexpected("Device authorization failed with HTTP " + std::to_string(response.status));
        }

        // In this flow the auth service creates the PKCE pair and returns the
        // verifier only after approval. Its hosted callback URI replaces the
        // localhost redirect used by OAuthLogin.
        const auto code = json::stringAt(response.body, {"authorization_code"});
        const auto verifier = json::stringAt(response.body, {"code_verifier"});
        if (!code || !verifier) return std::unexpected("Device authorization returned an incomplete response");
        return exchangeAuthorizationCode(options, options.issuer + "/deviceauth/callback", *verifier, *code);
    }
    return std::unexpected("Device authorization timed out");
}

// Everything that must survive between start() and finish() lives here:
// the listening socket, the exact redirect URI, and the two per-login
// secrets. Keeping it behind the PImpl also keeps POSIX socket details out
// of oauth.h.
struct OAuthLogin::Impl {
    OAuthOptions options;
    io::File listener;
    std::uint16_t callback_port = 0;
    std::string redirect_uri;
    std::string code_verifier;
    std::string state;
    std::string authorization_url;
    bool finish_called = false;
};

OAuthLogin::OAuthLogin(std::unique_ptr<Impl> implementation) : implementation_(std::move(implementation)) {}

OAuthLogin::OAuthLogin(OAuthLogin&&) noexcept = default;
OAuthLogin& OAuthLogin::operator=(OAuthLogin&&) noexcept = default;
OAuthLogin::~OAuthLogin() = default;

// Start listening before returning the URL. Otherwise a fast browser could
// complete authorization before the callback socket exists.
std::expected<OAuthLogin, std::string> OAuthLogin::start(OAuthOptions requested) {
    TRY(options, prepareOptions(std::move(requested)));

    auto bound = bindListener(options.callback_port);
    // The Codex client has two registered redirects. Only fall back when the
    // preferred port is occupied; other bind errors should remain visible.
    if (!bound && bound.error().error_number == EADDRINUSE && options.callback_port != 0 &&
        options.fallback_callback_port != options.callback_port) {
        bound = bindListener(options.fallback_callback_port);
    }
    if (!bound) {
        return std::unexpected(bound.error().message);
    }

    auto implementation = std::make_unique<Impl>();
    implementation->options = std::move(options);
    implementation->listener = std::move(bound->socket);
    implementation->callback_port = bound->port;
    implementation->redirect_uri =
        concat({"http://localhost:", std::to_string(bound->port), callbackPath(implementation->options.provider)});
    implementation->code_verifier = randomBase64Url(64);
    implementation->state = randomBase64Url(32);
    const std::string challenge = sha256Base64Url(implementation->code_verifier);
    implementation->authorization_url =
        buildAuthorizationUrl(implementation->options, implementation->redirect_uri, challenge, implementation->state);
    return OAuthLogin(std::move(implementation));
}

const std::string& OAuthLogin::authorizationUrl() const {
    static const std::string empty;
    return implementation_ ? implementation_->authorization_url : empty;
}

std::uint16_t OAuthLogin::callbackPort() const { return implementation_ ? implementation_->callback_port : 0; }

std::expected<OAuthCredentials, std::string> OAuthLogin::finish(const std::chrono::seconds timeout) {
    if (!implementation_) {
        return std::unexpected("OAuth login object has been moved from");
    }
    if (implementation_->finish_called) {
        return std::unexpected("OAuth login has already been finished");
    }
    if (timeout <= std::chrono::seconds::zero()) {
        return std::unexpected("OAuth callback timeout must be greater than zero");
    }
    implementation_->finish_called = true;
    const auto deadline = Clock::now() + timeout;

    // Browsers may request unrelated paths, and a local process may send a
    // callback with the wrong state. Respond to those requests but keep
    // waiting; only a callback carrying our state is terminal.
    while (implementation_->listener) {
        auto connection = acceptBefore(implementation_->listener.get(), deadline);
        if (!connection) {
            cancel();
            return std::unexpected(connection.error());
        }
        if (auto result = handleCallback(connection->get(), deadline)) {
            return std::move(*result);
        }
    }
    return std::unexpected("OAuth login was cancelled");
}

std::optional<std::expected<OAuthCredentials, std::string>> OAuthLogin::handleCallback(
    const int connection, const std::chrono::steady_clock::time_point deadline) {
    using Result = std::expected<OAuthCredentials, std::string>;
    const std::optional<std::string> target = readGetTarget(connection, deadline);
    if (!target) {
        return std::nullopt;
    }

    // A login that cannot succeed any more: the browser and the caller get the
    // same message.
    const auto fail = [this, connection](const HttpStatus status, std::string message) {
        sendHttpResponse(connection, status, message);
        cancel();
        return Result(std::unexpected(std::move(message)));
    };

    const std::size_t question = std::min(target->find('?'), target->size());
    const std::string_view path = std::string_view(*target).substr(0, question);
    const std::string_view query = std::string_view(*target).substr(std::min(question + 1, target->size()));
    if (path == "/cancel") {
        sendHttpResponse(connection, http_ok, "Login cancelled.");
        cancel();
        return Result(std::unexpected("OAuth login was cancelled"));
    }
    if (path != callbackPath(implementation_->options.provider)) {
        sendHttpResponse(connection, http_not_found, "Not Found");
        return std::nullopt;
    }

    auto parameters = parseQuery(query);
    if (!parameters) {
        sendHttpResponse(connection, http_bad_request, parameters.error());
        return std::nullopt;
    }
    // State authenticates the localhost callback and prevents another
    // page or process from completing this login attempt with its code.
    const auto state = parameters->find("state");
    if (state == parameters->end() || !constantTimeEqual(state->second, implementation_->state)) {
        sendHttpResponse(connection, http_bad_request, "OAuth state mismatch");
        return std::nullopt;
    }

    if (std::optional<std::string> message = callbackError(*parameters)) {
        return fail(http_bad_request, std::move(*message));
    }
    const auto code = parameters->find("code");
    if (code == parameters->end() || code->second.empty()) {
        return fail(http_bad_request, "OAuth callback has no authorization code");
    }

    // The callback has been authenticated by state. Stop accepting
    // requests before the network exchange so there is only one
    // terminal callback.
    implementation_->listener = io::File();
    auto credentials = exchangeAuthorizationCode(implementation_->options, implementation_->redirect_uri,
                                                 implementation_->code_verifier, code->second, implementation_->state);
    if (!credentials) return fail(http_login_failed, std::move(credentials.error()));
    cancel();
    sendHttpResponse(connection, http_ok, "Login complete. You can close this browser window.");
    return credentials;
}

void OAuthLogin::cancel() {
    if (!implementation_) return;
    implementation_->listener = io::File();
    implementation_->code_verifier.clear();
    implementation_->state.clear();
}

std::expected<std::optional<OAuthCredentials>, std::string> loadOAuthCredentials(const Provider provider) {
    TRY(path, credentialsPath(provider));
    TRY(contents, readSmallFile(path));
    if (!contents) return std::nullopt;

    // Ignore unrelated Codex fields and read only the token object this API
    // owns. That keeps the loader compatible as auth.json grows new fields.
    const auto tokens = json::findJsonMember(*contents, "tokens");
    if (!tokens) return std::unexpected("Could not parse OAuth credentials: " + tokens.error());
    const std::optional<std::string_view>& token_set = *tokens;
    if (!token_set) return std::unexpected("OAuth credentials file has no token set");

    std::optional<OAuthCredentials> credentials = readTokens(*token_set, provider);
    if (!credentials) return std::unexpected("OAuth credentials file has an incomplete token set");
    auto account = optionalStringOrNull(*token_set, "account_id");
    if (!account) return std::unexpected("Could not parse OAuth credentials account ID: " + account.error());
    credentials->account_id = std::move(*account).value_or(std::string{});
    TRY_VOID(validateCredentials(*credentials));
    return credentials;
}

std::expected<void, std::string> saveOAuthCredentials(const OAuthCredentials& credentials) {
    TRY(path, credentialsPath(credentials.provider));
    TRY_VOID(validateCredentials(credentials));
    if (credentials.provider == Provider::Anthropic) {
        return writeFileAtomically(
            path,
            json::object(R"({"tokens":{"access_token":$,"refresh_token":$,"account_id":$},"last_refresh":$})",
                         credentials.access_token, credentials.refresh_token, credentials.account_id, utcTimestamp()));
    }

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

std::expected<void, std::string> renewAccessToken(AgentConfig& config) {
    TRY(path, credentialsPath(config.provider));
    auto lock_path = path;
    lock_path.replace_extension("lock");
    const io::File lock(lock_path.native(), O_RDWR | O_CREAT, 0600);
    if (!lock || ::flock(lock.get(), LOCK_EX) != 0)
        return std::unexpected(io::systemError("Could not lock credentials"));

    // Edit the file's text, so that everything else in it stays as it is.
    TRY(file, readSmallFile(path));
    if (!file) return std::unexpected("Logged out during refresh");
    auto& contents = *file;
    const auto saved = [&contents](const std::string_view key) {
        return json::stringAt(contents, {"tokens", key}).value_or("");
    };
    if (saved("account_id") != config.account_id) return std::unexpected("Saved credentials have another account");
    if (saved("access_token") == config.access_token) {
        const auto options = oauthOptions(config.provider);
        // Not interruptible: the issuer may already have replaced the refresh
        // token, and a lost answer would end the login.
        TRY(response,
            send(options, {.path = "/oauth/token",
                           .content_type = json_content,
                           .body = json::object(R"({"client_id":$,"grant_type":"refresh_token","refresh_token":$})",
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
        const auto token = saved("access_token");
        if (token.empty() || containsNewline(token) || token == config.access_token)
            return std::unexpected("No valid new access token");
        TRY_VOID(writeFileAtomically(path, contents));
    }
    auto token = saved("access_token");
    if (token.empty() || containsNewline(token)) return std::unexpected("Invalid renewed access token");
    config.access_token = std::move(token);
    return {};
}

// unlink() removes only a file or symlink; unlike filesystem::remove it will
// never delete an empty directory accidentally passed as the auth path.
std::expected<bool, std::string> logoutOAuth(const Provider provider) {
    TRY(path, credentialsPath(provider));
    if (::unlink(path.c_str()) == 0) return true;
    if (errno == ENOENT) return false;
    return std::unexpected(io::systemError("Could not delete OAuth credentials"));
}

// These are the only OAuth values consumed by api.cpp request headers.
void applyOAuthCredentials(AgentConfig& config, const OAuthCredentials& credentials) {
    config.access_token = credentials.access_token;
    config.account_id = credentials.account_id;
}

}  // namespace microcodex

MICROCODEX_SIZE_END
