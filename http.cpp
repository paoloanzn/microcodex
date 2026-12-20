// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#include "http.h"

// A small HTTP/1.1 client on BearSSL. It covers what microcodex needs: http
// and https URLs, an HTTP proxy from the environment (CONNECT tunnels for
// https), NO_PROXY, Content-Length, chunked and close-delimited bodies, idle and
// total timeouts, and prompt interruption through the request's stop token.
// Each request uses its own connection, closed when the response ends.

#include <bearssl_ec.h>
#include <bearssl_hash.h>
#include <bearssl_pem.h>
#include <bearssl_prf.h>
#include <bearssl_rsa.h>
#include <bearssl_ssl.h>
#include <bearssl_x509.h>
#include <netdb.h>

#include <netinet/in.h>  // IWYU pragma: keep (IPPROTO_TCP on macOS)
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#ifdef __APPLE__
#include <dns_sd.h>

#include <arpa/inet.h>
#include <fcntl.h>

#include <charconv>
#include <cstring>
#include <type_traits>
#endif

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <expected>
#include <initializer_list>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include "concat.h"
#include "io.h"
#include "size-policy.h"

MICROCODEX_SIZE_BEGIN

namespace microcodex {

namespace {

using Clock = std::chrono::steady_clock;

char lower(const char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; }

bool equalsIgnoringCase(const std::string_view left, const std::string_view right) {
    return std::ranges::equal(left, right, [](const char a, const char b) { return lower(a) == lower(b); });
}

std::string_view trim(std::string_view text) {
    while (!text.empty() && (text.front() == ' ' || text.front() == '\t')) text.remove_prefix(1);
    while (!text.empty() && (text.back() == ' ' || text.back() == '\t' || text.back() == '\r' || text.back() == '\n')) {
        text.remove_suffix(1);
    }
    return text;
}

std::string errorText(const int error) { return std::generic_category().message(error); }

// Parses the leading digits of `text` in base 10 or 16; nullopt when there is
// no digit or the value overflows.
std::optional<std::uint64_t> parseNumber(const std::string_view text, const unsigned base) {
    std::uint64_t value = 0;
    bool any_digit = false;
    for (const char c : text) {
        unsigned digit = 0;
        if (c >= '0' && c <= '9') {
            digit = static_cast<unsigned>(c - '0');
        } else if (base == 16 && lower(c) >= 'a' && lower(c) <= 'f') {
            digit = static_cast<unsigned>(lower(c) - 'a' + 10);
        } else {
            break;
        }
        if (value > (std::numeric_limits<std::uint64_t>::max() - digit) / base) return std::nullopt;
        value = (value * base) + digit;
        any_digit = true;
    }
    return any_digit ? std::optional(value) : std::nullopt;
}

// The status code of an "HTTP/1.1 200 OK" line.
std::optional<std::uint64_t> parseStatus(const std::string_view line) {
    if (!line.starts_with("HTTP/") || line.size() < 12) return std::nullopt;
    return parseNumber(line.substr(9, 3), 10);
}

// --- Trust anchors -----------------------------------------------------------

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): BearSSL's destination callback signature.
void appendBytes(void* context, const void* data, const std::size_t size) {
    auto& out = *static_cast<std::vector<unsigned char>*>(context);
    const std::span bytes(static_cast<const unsigned char*>(data), size);
    out.insert(out.end(), bytes.begin(), bytes.end());
}

// The trusted root certificates as BearSSL trust anchors: each root's name and
// public key, about 400 bytes per root. They are loaded once, from
// SSL_CERT_FILE when it is set, and otherwise from the first CA bundle found
// in the usual places.
class TrustStore {
public:
    static const TrustStore& system() {
        static const TrustStore store = [] {
            TrustStore loaded;
            // A configured bundle is used alone, so a mistyped path cannot
            // fall back to a wider set of roots.
            if (const char* file = std::getenv("SSL_CERT_FILE"); file != nullptr && *file != '\0') {
                const std::optional<std::string> pem = io::readAll(file);
                if (!pem) {
                    loaded.error_ = std::string("Could not read SSL_CERT_FILE ") + file;
                } else if (loaded.loadPem(*pem); loaded.anchors_.empty()) {
                    loaded.error_ = std::string("No CA certificates in SSL_CERT_FILE ") + file;
                }
                return loaded;
            }
            // Debian, Ubuntu and Alpine; Fedora and RHEL; openSUSE; macOS and
            // the BSDs; older RHEL.
            for (const char* path : {"/etc/ssl/certs/ca-certificates.crt", "/etc/pki/tls/certs/ca-bundle.crt",
                                     "/etc/ssl/ca-bundle.pem", "/etc/ssl/cert.pem", "/etc/pki/tls/cacert.pem"}) {
                if (const std::optional<std::string> pem = io::readAll(path)) loaded.loadPem(*pem);
                if (!loaded.anchors_.empty()) return loaded;
            }
            loaded.error_ = "No trusted CA certificates found; set SSL_CERT_FILE to a CA bundle";
            return loaded;
        }();
        return store;
    }

    [[nodiscard]] std::span<const br_x509_trust_anchor> anchors() const { return anchors_; }
    // Why no roots could be loaded; empty when anchors() has some.
    [[nodiscard]] const std::string& error() const { return error_; }

private:
    // Copies key material into storage that outlives the decoder. Each copy is
    // its own vector, so its bytes stay in place as more are added.
    unsigned char* keep(const unsigned char* data, const std::size_t size) {
        const std::span bytes(data, size);
        return storage_.emplace_back(bytes.begin(), bytes.end()).data();
    }

    void addCertificate(const std::vector<unsigned char>& der) {
        std::vector<unsigned char> name;
        br_x509_decoder_context decoder{};
        br_x509_decoder_init(&decoder, &appendBytes, &name);
        br_x509_decoder_push(&decoder, der.data(), der.size());
        const br_x509_pkey* key = br_x509_decoder_get_pkey(&decoder);
        if (key == nullptr) return;

        br_x509_trust_anchor anchor{};
        anchor.dn.data = keep(name.data(), name.size());
        anchor.dn.len = name.size();
        anchor.flags = br_x509_decoder_isCA(&decoder) != 0 ? BR_X509_TA_CA : 0;
        anchor.pkey.key_type = key->key_type;
        // NOLINTBEGIN(cppcoreguidelines-pro-type-union-access): BearSSL tags the key union with key_type.
        if (key->key_type == BR_KEYTYPE_RSA) {
            anchor.pkey.key.rsa = {.n = keep(key->key.rsa.n, key->key.rsa.nlen),
                                   .nlen = key->key.rsa.nlen,
                                   .e = keep(key->key.rsa.e, key->key.rsa.elen),
                                   .elen = key->key.rsa.elen};
        } else if (key->key_type == BR_KEYTYPE_EC) {
            anchor.pkey.key.ec = {
                .curve = key->key.ec.curve, .q = keep(key->key.ec.q, key->key.ec.qlen), .qlen = key->key.ec.qlen};
        } else {
            return;
        }
        // NOLINTEND(cppcoreguidelines-pro-type-union-access)
        anchors_.push_back(anchor);
    }

    void loadPem(const std::string_view pem) {
        br_pem_decoder_context decoder{};
        br_pem_decoder_init(&decoder);
        std::vector<unsigned char> der;
        bool in_certificate = false;
        // A final newline lets the decoder end a last object that lacks one.
        for (std::string_view rest : {pem, std::string_view("\n")}) {
            while (!rest.empty()) {
                rest.remove_prefix(br_pem_decoder_push(&decoder, rest.data(), rest.size()));
                switch (br_pem_decoder_event(&decoder)) {
                    case BR_PEM_BEGIN_OBJ: {
                        const std::string_view name = br_pem_decoder_name(&decoder);
                        in_certificate = name == "CERTIFICATE" || name == "X509 CERTIFICATE";
                        der.clear();
                        br_pem_decoder_setdest(&decoder, in_certificate ? &appendBytes : nullptr, &der);
                        break;
                    }
                    case BR_PEM_END_OBJ:
                        if (in_certificate) addCertificate(der);
                        in_certificate = false;
                        break;
                    case BR_PEM_ERROR: return;
                    default: break;
                }
            }
        }
    }

    std::vector<br_x509_trust_anchor> anchors_;
    std::vector<std::vector<unsigned char>> storage_;
    std::string error_;
};

// A TLS 1.2 client with only forward-secret AEAD cipher suites. Configuring
// it by hand, instead of br_ssl_client_init_full(), keeps CBC, 3DES, static RSA
// key exchange and SHA-1 out of the executable.
void initClient(br_ssl_client_context& client, br_x509_minimal_context& x509,
                const std::span<const br_x509_trust_anchor> anchors) {
    static constexpr std::array<std::uint16_t, 6> suites{
        BR_TLS_ECDHE_ECDSA_WITH_CHACHA20_POLY1305_SHA256, BR_TLS_ECDHE_RSA_WITH_CHACHA20_POLY1305_SHA256,
        BR_TLS_ECDHE_ECDSA_WITH_AES_128_GCM_SHA256,       BR_TLS_ECDHE_RSA_WITH_AES_128_GCM_SHA256,
        BR_TLS_ECDHE_ECDSA_WITH_AES_256_GCM_SHA384,       BR_TLS_ECDHE_RSA_WITH_AES_256_GCM_SHA384,
    };
    br_ssl_client_zero(&client);
    br_ssl_engine_set_versions(&client.eng, BR_TLS12, BR_TLS12);
    br_x509_minimal_init(&x509, &br_sha256_vtable, anchors.data(), anchors.size());
    br_x509_minimal_set_hash(&x509, br_sha256_ID, &br_sha256_vtable);
    br_x509_minimal_set_hash(&x509, br_sha384_ID, &br_sha384_vtable);
    br_x509_minimal_set_hash(&x509, br_sha512_ID, &br_sha512_vtable);
    br_x509_minimal_set_rsa(&x509, br_rsa_pkcs1_vrfy_get_default());
    br_x509_minimal_set_ecdsa(&x509, br_ec_get_default(), br_ecdsa_vrfy_asn1_get_default());
    br_ssl_engine_set_suites(&client.eng, suites.data(), suites.size());
    br_ssl_engine_set_default_ecdsa(&client.eng);
    br_ssl_client_set_default_rsapub(&client);
    br_ssl_engine_set_default_rsavrfy(&client.eng);
    br_ssl_engine_set_hash(&client.eng, br_sha256_ID, &br_sha256_vtable);
    br_ssl_engine_set_hash(&client.eng, br_sha384_ID, &br_sha384_vtable);
    br_ssl_engine_set_prf_sha256(&client.eng, &br_tls12_sha256_prf);
    br_ssl_engine_set_prf_sha384(&client.eng, &br_tls12_sha384_prf);
    br_ssl_engine_set_default_aes_gcm(&client.eng);
    br_ssl_engine_set_default_chapol(&client.eng);
    br_ssl_engine_set_x509(&client.eng, &x509.vtable);
}

std::string certificateProblem(const int error) {
    switch (error) {
        case BR_ERR_X509_NOT_TRUSTED: return "unable to get local issuer certificate";
        case BR_ERR_X509_EXPIRED: return "certificate has expired or is not yet valid";
        case BR_ERR_X509_BAD_SERVER_NAME: return "certificate does not match the host name";
        default: return "X.509 error " + std::to_string(error);
    }
}

// --- Transport ---------------------------------------------------------------

// A failed step. Transient failures (name lookup, connection, timeouts, a cut
// transfer) may succeed on retry; configuration and certificate errors not.
struct Failure {
    std::string message;
    bool transient = false;
};

#ifdef MSG_NOSIGNAL
constexpr int send_flags = MSG_NOSIGNAL;
#else
constexpr int send_flags = 0;  // macOS: SO_NOSIGPIPE is set on the socket instead
#endif

// A non-blocking, close-on-exec stream socket that never raises SIGPIPE.
int openSocket(const int family) {
    const int enable = 1;
#ifndef __APPLE__
    const int socket = ::socket(family, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, IPPROTO_TCP);
    if (socket < 0) return -1;
#else
    const int socket = ::socket(family, SOCK_STREAM, IPPROTO_TCP);
    if (socket < 0) return -1;
    // NOLINTBEGIN(cppcoreguidelines-pro-type-vararg): fcntl(2) is variadic for its argument.
    const int status_flags = ::fcntl(socket, F_GETFL);
    if (::fcntl(socket, F_SETFD, FD_CLOEXEC) != 0 || status_flags < 0 ||
        ::fcntl(socket, F_SETFL, status_flags | O_NONBLOCK) != 0 ||
        ::setsockopt(socket, SOL_SOCKET, SO_NOSIGPIPE, &enable, sizeof enable) != 0) {
        ::close(socket);
        return -1;
    }
    // NOLINTEND(cppcoreguidelines-pro-type-vararg)
#endif
    // A request is written in parts (head, then body). Without Nagle's delay
    // the last part leaves at once instead of waiting for an acknowledgement.
    static_cast<void>(::setsockopt(socket, IPPROTO_TCP, TCP_NODELAY, &enable, sizeof enable));
    return socket;
}

using Addresses = std::unique_ptr<addrinfo, decltype(&::freeaddrinfo)>;

// One connection to a server or proxy, optionally carrying TLS. Every wait
// polls in short slices, so a stop request or a timeout ends it promptly.
class Connection {
public:
    explicit Connection(const HttpRequest& request)
        : request_(request),
          deadline_(request.total_timeout_seconds > 0
                        ? Clock::now() + std::chrono::seconds(request.total_timeout_seconds)
                        : Clock::time_point::max()) {}
    Connection(const Connection&) = delete;
    Connection& operator=(const Connection&) = delete;
    Connection(Connection&&) = delete;
    Connection& operator=(Connection&&) = delete;
    ~Connection() {
        if (socket_ >= 0) ::close(socket_);
    }

    std::optional<Failure> connect(const std::string& host, const std::string& port) {
        const auto idle_deadline = idleDeadline();
#ifdef __APPLE__
        if (tryDnsAddress(host, port, idle_deadline)) return std::nullopt;
        if (auto ended = waitEnded(idle_deadline)) return ended;
#endif
        std::expected<Addresses, Failure> addresses = resolve(host, port, idle_deadline);
        if (!addresses) return std::move(addresses.error());
        int last_error = ECONNREFUSED;
        for (const addrinfo* address = addresses->get(); address != nullptr; address = address->ai_next) {
            auto result = connectAddress(address->ai_addr, address->ai_addrlen, idleDeadline());
            if (!result) return std::move(result.error());
            if (*result == 0) return std::nullopt;
            last_error = *result;
        }
        return Failure{.message = concat({"Failed to connect to ", host, " port ", port, ": ", errorText(last_error)}),
                       .transient = true};
    }

    std::optional<Failure> startTls(const std::string& host) {
        const TrustStore& store = TrustStore::system();
        if (!store.error().empty()) return Failure{.message = store.error()};
        tls_ = std::make_unique<Tls>();
        initClient(tls_->client, tls_->x509, store.anchors());
        br_ssl_engine_set_buffer(&tls_->client.eng, tls_->buffer.data(), tls_->buffer.size(), 1);
        if (br_ssl_client_reset(&tls_->client, host.c_str(), 0) == 0) return tlsFailure("TLS setup failed");
        br_sslio_init(&tls_->io, &tls_->client.eng, &Connection::tlsRead, this, &Connection::tlsWrite, this);
        return std::nullopt;
    }

    // Sends the parts in order, without joining them into one copy, and
    // flushes TLS once at the end.
    std::optional<Failure> writeAll(const std::initializer_list<std::string_view> parts) {
        for (std::string_view data : parts) {
            if (tls_) {
                if (br_sslio_write_all(&tls_->io, data.data(), data.size()) != 0) return tlsFailure("Send failure");
                continue;
            }
            while (!data.empty()) {
                const ssize_t sent = send(data.data(), data.size());
                if (sent < 0) return failure_;
                data.remove_prefix(static_cast<std::size_t>(sent));
            }
        }
        if (tls_ && br_sslio_flush(&tls_->io) != 0) return tlsFailure("Send failure");
        return std::nullopt;
    }

    // Returns the bytes read, 0 at the end of the stream, or -1 with failure()
    // set.
    ssize_t read(const std::span<char> buffer) {
        if (!tls_) return receive(buffer.data(), buffer.size());
        const int count = br_sslio_read(&tls_->io, buffer.data(), buffer.size());
        if (count > 0) return count;
        // A clean TLS close, or a TCP close without close_notify, which many
        // servers send; the HTTP framing still detects a cut response.
        if (br_ssl_engine_last_error(&tls_->client.eng) == BR_ERR_OK || (end_of_stream_ && !failure_)) return 0;
        failure_ = tlsFailure("Receive failure");
        return -1;
    }

    [[nodiscard]] const std::optional<Failure>& failure() const { return failure_; }

private:
    struct Tls {
        br_ssl_client_context client;
        br_x509_minimal_context x509;
        br_sslio_context io;
        std::array<unsigned char, BR_SSL_BUFSIZE_BIDI> buffer;
    };

    std::optional<Failure> tlsFailure(const std::string& what) {
        if (failure_) return failure_;
        const int error = br_ssl_engine_last_error(&tls_->client.eng);
        if (error >= BR_ERR_X509_OK) return Failure{.message = "SSL certificate problem: " + certificateProblem(error)};
        return Failure{.message = concat({what, " (TLS error ", std::to_string(error), ")"}), .transient = true};
    }

    [[nodiscard]] Clock::time_point idleDeadline() const {
        return request_.idle_timeout_seconds > 0 ? Clock::now() + std::chrono::seconds(request_.idle_timeout_seconds)
                                                 : Clock::time_point::max();
    }

    // A stop request or a passed deadline, if the wait has to end.
    [[nodiscard]] std::optional<Failure> waitEnded(const Clock::time_point idle_deadline) const {
        if (request_.stop_token.stop_requested()) return Failure{.message = "HTTP request interrupted"};
        const Clock::time_point now = Clock::now();
        if (now >= deadline_) {
            return Failure{.message = concat({"Operation timed out after ",
                                              std::to_string(request_.total_timeout_seconds * 1000), " milliseconds"}),
                           .transient = true};
        }
        if (now >= idle_deadline) {
            return Failure{.message = concat({"Operation too slow: no data for ",
                                              std::to_string(request_.idle_timeout_seconds), " seconds"}),
                           .transient = true};
        }
        return std::nullopt;
    }

    // Zero on success, socket errno for an unusable address, or a request wait error.
    std::expected<int, Failure> connectAddress(const sockaddr* address, const socklen_t length,
                                               const Clock::time_point idle_deadline) {
        const int socket = openSocket(address->sa_family);
        if (socket < 0) return errno;
        int error = 0;
        if (::connect(socket, address, length) != 0 && errno != EINPROGRESS) {
            error = errno;
        } else {
            if (auto waited = waitFor(socket, POLLOUT, idle_deadline)) {
                ::close(socket);
                return std::unexpected(std::move(*waited));
            }
            socklen_t size = sizeof error;
            if (::getsockopt(socket, SOL_SOCKET, SO_ERROR, &error, &size) != 0) error = errno;
        }
        if (error == 0) {
            socket_ = socket;
        } else {
            ::close(socket);
        }
        return error;
    }

#ifdef __APPLE__
    // getaddrinfo for a DNS name loads Network.framework and its dependencies
    // for the process lifetime. Ask mDNSResponder for a first candidate instead.
    // This is only a fast path: if it cannot connect promptly, getaddrinfo
    // still supplies the full ordered address list and handles other name sources.
    bool tryDnsAddress(const std::string& host, const std::string& port, const Clock::time_point idle_deadline) {
        in_addr literal{};
        if (!host.contains('.') || host.contains(':') || ::inet_aton(host.c_str(), &literal) != 0) return false;
        std::uint16_t tcp_port = 0;
        const char* end = port.data() + port.size();
        const auto parsed = std::from_chars(port.data(), end, tcp_port);
        if (parsed.ec != std::errc{} || parsed.ptr != end) return false;
        const auto until = std::min({idle_deadline, deadline_, Clock::now() + std::chrono::seconds(1)});
        auto answer = awaitLookup(
            [host = host, tcp_port, until] { return firstDnsAddress(host, htons(tcp_port), until); }, until);
        if (!answer || answer->ss_family == AF_UNSPEC) return false;
        auto connected = connectAddress(reinterpret_cast<const sockaddr*>(&*answer), answer->ss_len, until);
        return connected && *connected == 0;
    }

    // Setup can block waiting for mDNSResponder's acknowledgement. Keep the
    // query and callback context on the worker, even if the request has left.
    static sockaddr_storage firstDnsAddress(const std::string& host, const std::uint16_t port,
                                            const Clock::time_point until) {
        struct Answer {
            sockaddr_storage address{};
            std::uint16_t port = 0;
        } answer{.port = port};
        const auto reply = [](DNSServiceRef, DNSServiceFlags flags, std::uint32_t interface_index,
                              DNSServiceErrorType error, const char*, const sockaddr* address, std::uint32_t,
                              void* context) {
            auto& out = *static_cast<Answer*>(context);
            if (error != kDNSServiceErr_NoError || (flags & kDNSServiceFlagsAdd) == 0 || !address ||
                out.address.ss_family != AF_UNSPEC)
                return;
            if (address->sa_family == AF_INET) {
                sockaddr_in v4 = *reinterpret_cast<const sockaddr_in*>(address);
                v4.sin_port = out.port;
                std::memcpy(&out.address, &v4, sizeof v4);
            } else if (address->sa_family == AF_INET6) {
                sockaddr_in6 v6 = *reinterpret_cast<const sockaddr_in6*>(address);
                v6.sin6_port = out.port;
                if (IN6_IS_ADDR_LINKLOCAL(&v6.sin6_addr) && v6.sin6_scope_id == 0) v6.sin6_scope_id = interface_index;
                std::memcpy(&out.address, &v6, sizeof v6);
            }
        };
        DNSServiceRef ref = nullptr;
        // Protocol 0 lets the system choose the address families for this network.
        if (DNSServiceGetAddrInfo(&ref, 0, 0, 0, host.c_str(), reply, &answer) != kDNSServiceErr_NoError) return {};
        const std::unique_ptr<std::remove_pointer_t<DNSServiceRef>, decltype(&DNSServiceRefDeallocate)> query(
            ref, &DNSServiceRefDeallocate);
        pollfd entry{.fd = DNSServiceRefSockFD(query.get()), .events = POLLIN, .revents = 0};
        const auto remaining = std::chrono::ceil<std::chrono::milliseconds>(until - Clock::now()).count();
        if (entry.fd < 0 || remaining <= 0 || ::poll(&entry, 1, static_cast<int>(remaining)) <= 0 ||
            DNSServiceProcessResult(query.get()) != kDNSServiceErr_NoError)
            return {};
        return answer.address;
    }
#endif

    // Resolver calls cannot be interrupted. The worker owns its inputs and
    // result so the request can leave at its deadline without joining it.
    template <typename Work>
    [[nodiscard]] auto awaitLookup(Work work, const Clock::time_point idle_deadline) const
        -> std::expected<decltype(work()), Failure> {
        struct Lookup {
            std::mutex mutex;
            std::condition_variable finished;
            std::optional<decltype(work())> result;
        };
        const auto lookup = std::make_shared<Lookup>();
        try {
            std::thread([lookup, work = std::move(work)] {
                auto result = work();
                const std::scoped_lock lock(lookup->mutex);
                lookup->result.emplace(std::move(result));
                lookup->finished.notify_one();
            }).detach();
        } catch (const std::system_error& error) {
            return std::unexpected(
                Failure{.message = std::string("Could not start name resolution: ") + error.what(), .transient = true});
        }
        std::unique_lock lock(lookup->mutex);
        auto& result = lookup->result;
        for (;;) {
            if (auto ended = waitEnded(idle_deadline)) return std::unexpected(std::move(*ended));
            if (result) return std::move(*result);
            lookup->finished.wait_until(
                lock, std::min({idle_deadline, deadline_, Clock::now() + std::chrono::milliseconds(100)}));
        }
    }

    [[nodiscard]] std::expected<Addresses, Failure> resolve(const std::string& host, const std::string& port,
                                                            const Clock::time_point idle_deadline) const {
        auto addresses = awaitLookup(
            [host, port] {
                addrinfo hints{};
                hints.ai_family = AF_UNSPEC;
                hints.ai_socktype = SOCK_STREAM;
                addrinfo* found = nullptr;
                if (::getaddrinfo(host.c_str(), port.c_str(), &hints, &found) != 0) found = nullptr;
                return Addresses(found, &::freeaddrinfo);
            },
            idle_deadline);
        if (addresses && !*addresses) {
            return std::unexpected(Failure{.message = "Could not resolve host: " + host, .transient = true});
        }
        return addresses;
    }

    std::optional<Failure> waitFor(const int socket, const short events) {
        return waitFor(socket, events, idleDeadline());
    }

    std::optional<Failure> waitFor(const int socket, const short events, const Clock::time_point idle_deadline) {
        for (;;) {
            if (std::optional<Failure> ended = waitEnded(idle_deadline)) return ended;
            pollfd entry{.fd = socket, .events = events, .revents = 0};
            const int ready = ::poll(&entry, 1, 100);
            if (ready > 0) return std::nullopt;
            if (ready < 0 && errno != EINTR) return Failure{.message = errorText(errno), .transient = true};
        }
    }

    ssize_t receive(void* data, const std::size_t size) {
        for (;;) {
            const ssize_t count = ::recv(socket_, data, size, 0);
            if (count >= 0) {
                end_of_stream_ = count == 0;
                return count;
            }
            if (errno != EAGAIN && errno != EINTR) {  // EWOULDBLOCK is EAGAIN on Linux and macOS
                failure_ = Failure{.message = "Receive failure: " + errorText(errno), .transient = true};
                return -1;
            }
            failure_ = waitFor(socket_, POLLIN);
            if (failure_) return -1;
        }
    }

    ssize_t send(const void* data, const std::size_t size) {
        for (;;) {
            const ssize_t count = ::send(socket_, data, size, send_flags);
            if (count >= 0) return count;
            if (errno != EAGAIN && errno != EINTR) {  // EWOULDBLOCK is EAGAIN on Linux and macOS
                failure_ = Failure{.message = "Send failure: " + errorText(errno), .transient = true};
                return -1;
            }
            failure_ = waitFor(socket_, POLLOUT);
            if (failure_) return -1;
        }
    }

    // BearSSL's socket callbacks: bytes moved, or -1 for an error or the end
    // of the stream.
    static int tlsRead(void* context, unsigned char* data, const std::size_t size) {
        const ssize_t count = static_cast<Connection*>(context)->receive(data, size);
        return count > 0 ? static_cast<int>(count) : -1;
    }
    static int tlsWrite(void* context, const unsigned char* data, const std::size_t size) {
        const ssize_t count = static_cast<Connection*>(context)->send(data, size);
        return count > 0 ? static_cast<int>(count) : -1;
    }

    const HttpRequest& request_;
    Clock::time_point deadline_;
    int socket_ = -1;
    bool end_of_stream_ = false;
    std::unique_ptr<Tls> tls_;
    std::optional<Failure> failure_;
};

// --- URL and proxy -----------------------------------------------------------

struct Url {
    bool https = false;
    std::string host;
    std::string port;
    std::string target;  // path and query
    bool has_credentials = false;
};

std::optional<Url> parseUrl(const std::string_view text) {
    Url url;
    std::string_view rest;
    if (text.starts_with("https://")) {
        url.https = true;
        rest = text.substr(8);
    } else if (text.starts_with("http://")) {
        rest = text.substr(7);
    } else {
        return std::nullopt;
    }
    const std::size_t path = rest.find_first_of("/?#");
    std::string_view authority = rest.substr(0, path);
    url.target = path == std::string_view::npos || rest[path] == '#' ? "/" : std::string(rest.substr(path));
    if (url.target.front() == '?') url.target.insert(0, "/");
    url.target = url.target.substr(0, url.target.find('#'));
    if (const std::size_t at = authority.rfind('@'); at != std::string_view::npos) {
        url.has_credentials = true;
        authority.remove_prefix(at + 1);
    }
    std::size_t colon = authority.rfind(':');
    if (authority.starts_with('[')) {  // an IPv6 address
        const std::size_t close = authority.find(']');
        if (close == std::string_view::npos) return std::nullopt;
        url.host = std::string(authority.substr(1, close - 1));
        colon = authority.find(':', close);
    } else {
        url.host = std::string(authority.substr(0, colon));
    }
    if (colon == std::string_view::npos) {
        url.port = url.https ? "443" : "80";
    } else {
        url.port = std::string(authority.substr(colon + 1));
    }
    if (url.host.empty() || url.port.empty()) return std::nullopt;
    return url;
}

// The lowercase variable wins, as with curl; empty values count as unset.
const char* environment(const char* lowercase, const char* uppercase) {
    const char* value = std::getenv(lowercase);
    if ((value == nullptr || *value == '\0') && uppercase != nullptr) value = std::getenv(uppercase);
    return value != nullptr && *value != '\0' ? value : nullptr;
}

// NO_PROXY is a comma-separated list of host names, each matching itself and
// its subdomains, or "*" for every host.
bool bypassesProxy(const std::string_view host) {
    const char* list = environment("no_proxy", "NO_PROXY");
    if (list == nullptr) return false;
    for (std::string_view entries(list); !entries.empty();) {
        const std::size_t comma = entries.find(',');
        std::string_view entry = entries.substr(0, comma);
        entries = comma == std::string_view::npos ? std::string_view{} : entries.substr(comma + 1);
        while (entry.starts_with(' ')) entry.remove_prefix(1);
        while (entry.ends_with(' ')) entry.remove_suffix(1);
        if (entry == "*") return true;
        if (entry.starts_with('.')) entry.remove_prefix(1);
        if (entry.empty()) continue;
        if (equalsIgnoringCase(host, entry) ||
            (host.size() > entry.size() && equalsIgnoringCase(host.substr(host.size() - entry.size()), entry) &&
             host[host.size() - entry.size() - 1] == '.')) {
            return true;
        }
    }
    return false;
}

// The proxy for `url` from https_proxy or http_proxy, if any. As with curl,
// HTTP_PROXY in capitals is ignored: CGI servers set it from a request header.
std::expected<std::optional<Url>, Failure> proxyFor(const Url& url) {
    if (bypassesProxy(url.host)) return std::nullopt;
    const char* value = url.https ? environment("https_proxy", "HTTPS_PROXY") : environment("http_proxy", nullptr);
    if (value == nullptr) return std::nullopt;
    std::string text(value);
    if (text.find("://") == std::string::npos) text.insert(0, "http://");
    std::optional<Url> proxy = parseUrl(text);
    if (!proxy) return std::unexpected(Failure{.message = "Unsupported proxy URL: " + text});
    if (proxy->https) return std::unexpected(Failure{.message = "HTTPS proxies are not supported"});
    if (proxy->has_credentials) return std::unexpected(Failure{.message = "Proxy credentials are not supported"});
    return proxy;
}

// host:port as the Host header and CONNECT write it, with an IPv6 address in
// brackets. The port is left out when it is the scheme's default, unless
// `with_port` asks for it.
std::string authority(const Url& url, const bool with_port) {
    std::string text = url.host.contains(':') ? concat({"[", url.host, "]"}) : url.host;
    if (with_port || url.port != (url.https ? "443" : "80")) text += ":" + url.port;
    return text;
}

std::string requestHead(const HttpRequest& request, const Url& url, const bool via_proxy) {
    const bool has_accept = std::ranges::any_of(request.headers, [](const std::string_view header) {
        return equalsIgnoringCase(header.substr(0, header.find(':')), "Accept");
    });
    std::string head = request.method == HttpMethod::Post ? "POST " : "GET ";
    // Through a proxy, plain http requests name the whole URL.
    head += via_proxy && !url.https ? std::string(request.url) : url.target;
    head += concat({" HTTP/1.1\r\nHost: ", authority(url, false), "\r\nUser-Agent: microcodex\r\n"});
    if (!has_accept) head += "Accept: */*\r\n";
    for (const std::string& header : request.headers) head += header + "\r\n";
    if (request.method == HttpMethod::Post)
        head += concat({"Content-Length: ", std::to_string(request.body.size()), "\r\n"});
    head += "Connection: close\r\n\r\n";
    return head;
}

// --- Response ----------------------------------------------------------------

struct Handlers {
    HttpDataHandler body;
    HttpDataHandler header;
    void* user_data;
};

// Reads one response and hands its header lines and body to the caller's
// handlers. A step returns false once the transfer has to stop; result() then
// says why.
class Transfer {
public:
    Transfer(Connection& connection, const HttpRequest& request, const Handlers handlers)
        : connection_(connection), request_(request), handlers_(handlers) {}

    [[nodiscard]] long status() const { return status_; }
    [[nodiscard]] const std::optional<Failure>& failure() const { return failure_; }

    // Reads the status line and headers, skipping interim 1xx responses.
    bool readHead() {
        for (;;) {
            const std::optional<std::string> status_line = line();
            if (!status_line) return fail({.message = "Empty reply from server", .transient = true});
            const std::optional<std::uint64_t> status = parseStatus(*status_line);
            if (!status) return fail({.message = "Unsupported HTTP response"});
            status_ = static_cast<long>(*status);
            const bool interim = status_ >= 100 && status_ < 200;
            if (!interim) return deliverHeader(*status_line) && readHeaders();
            if (!skipHeaders()) return false;
        }
    }

    bool readBody() {
        if (status_ == 204 || status_ == 304) return true;
        if (chunked_) return readChunked();
        // With any other transfer coding the body ends with the connection,
        // whatever Content-Length says (RFC 9112 section 6.3).
        if (transfer_encoded_) content_length_.reset();
        std::uint64_t received = 0;
        while (!content_length_ || received < *content_length_) {
            if (buffer_.empty() && !fill(1)) {
                if (!content_length_ && !connection_.failure()) return true;  // the body ends with the connection
                return fail({.message = concat({"transfer closed with ",
                                                std::to_string(content_length_.value_or(received) - received),
                                                " bytes remaining to read"}),
                             .transient = true});
            }
            const std::size_t take =
                content_length_
                    ? static_cast<std::size_t>(std::min<std::uint64_t>(buffer_.size(), *content_length_ - received))
                    : buffer_.size();
            if (!deliverBody(std::string_view(buffer_).substr(0, take))) return false;
            received += take;
            buffer_.erase(0, take);
        }
        return true;
    }

    std::expected<HttpResponse, HttpError> result() {
        if (request_.stop_token.stop_requested())
            return std::unexpected(HttpError{.message = "HTTP request interrupted"});
        if (!callback_error_.empty()) return std::unexpected(HttpError{.message = std::move(callback_error_)});
        if (failure_) {
            // A cut error body (such as HTTP 401) is no evidence that the
            // request itself can succeed on retry.
            const bool retryable = failure_->transient && (status_ == 0 || (status_ >= 200 && status_ < 300));
            return std::unexpected(
                HttpError{.message = "HTTP request failed: " + failure_->message, .retryable = retryable});
        }
        return HttpResponse{.status = status_, .body = std::move(body_)};
    }

private:
    // Keeps the connection's own failure, which is more precise, if it has one.
    bool fail(Failure failure) {
        if (!failure_) failure_ = connection_.failure().value_or(std::move(failure));
        return false;
    }

    // Hands each header line, then the blank line ending them, to the caller.
    bool readHeaders() {
        for (;;) {
            const std::optional<std::string> header = line();
            if (!header) return fail({.message = "Incomplete response head", .transient = true});
            if (*header == "\r\n" || *header == "\n") return deliverHeader("\r\n");
            noteFraming(*header);
            if (!deliverHeader(*header)) return false;
        }
    }

    // Skips the header lines of an interim response.
    bool skipHeaders() {
        for (;;) {
            const std::optional<std::string> header = line();
            if (!header) return fail({.message = "Incomplete response head", .transient = true});
            if (*header == "\r\n" || *header == "\n") return true;
        }
    }

    // Buffers at least `count` bytes; false at the end of the stream or on a
    // read failure.
    bool fill(const std::size_t count) {
        std::array<char, 16384> chunk{};
        while (buffer_.size() < count) {
            const ssize_t received = connection_.read(chunk);
            if (received <= 0) return false;
            buffer_.append(chunk.data(), static_cast<std::size_t>(received));
        }
        return true;
    }

    // The next status, header or chunk-size line, with its line ending. A
    // line longer than maximum_line_bytes fails the transfer.
    std::optional<std::string> line() {
        std::size_t searched = 0;  // bytes already known to hold no newline
        for (;;) {
            const std::size_t end = buffer_.find('\n', searched);
            const std::size_t length = end == std::string::npos ? buffer_.size() : end + 1;
            if (length > maximum_line_bytes) {
                fail({.message = concat({"Response line exceeds ", std::to_string(maximum_line_bytes), " bytes"})});
                return std::nullopt;
            }
            if (end != std::string::npos) {
                std::string text = buffer_.substr(0, length);
                buffer_.erase(0, length);
                return text;
            }
            searched = buffer_.size();
            if (!fill(searched + 1)) return std::nullopt;
        }
    }

    void noteFraming(const std::string_view header) {
        const std::size_t colon = header.find(':');
        if (colon == std::string_view::npos) return;
        const std::string_view value = trim(header.substr(colon + 1));
        if (equalsIgnoringCase(header.substr(0, colon), "Content-Length")) {
            content_length_ = parseNumber(value, 10);
        } else if (equalsIgnoringCase(header.substr(0, colon), "Transfer-Encoding")) {
            // Codings are a comma-separated, case-insensitive list, applied in
            // order; the body is chunked when chunked is the last one. A
            // later Transfer-Encoding line adds codings after these.
            const std::size_t comma = value.rfind(',');
            std::string_view last = comma == std::string_view::npos ? value : value.substr(comma + 1);
            last = trim(last.substr(0, last.find(';')));
            transfer_encoded_ = true;
            chunked_ = equalsIgnoringCase(last, "chunked");
        }
    }

    bool readChunked() {
        for (;;) {
            const std::optional<std::string> size_line = line();
            if (!size_line) {
                return fail({.message = "transfer closed with outstanding read data remaining", .transient = true});
            }
            const std::optional<std::uint64_t> size = parseNumber(*size_line, 16);
            if (!size) return fail({.message = "Illegal or missing hexadecimal sequence in chunked-encoding"});
            if (*size == 0) return true;  // trailers are ignored; the connection closes
            for (std::uint64_t remaining = *size; remaining > 0;) {
                if (buffer_.empty() && !fill(1)) {
                    return fail({.message = "transfer closed with outstanding read data remaining", .transient = true});
                }
                const auto take = static_cast<std::size_t>(std::min<std::uint64_t>(buffer_.size(), remaining));
                if (!deliverBody(std::string_view(buffer_).substr(0, take))) return false;
                buffer_.erase(0, take);
                remaining -= take;
            }
            if (!line()) {  // the chunk's own line ending
                return fail({.message = "transfer closed with outstanding read data remaining", .transient = true});
            }
        }
    }

    bool deliverBody(const std::string_view data) {
        if (!deliver(handlers_.body, data, "HTTP body callback failed")) return false;
        const std::size_t remaining =
            request_.maximum_response_bytes - std::min(body_.size(), request_.maximum_response_bytes);
        body_.append(data.substr(0, remaining));
        if (handlers_.body == nullptr && data.size() > remaining) {
            callback_error_ = "HTTP response exceeds its size limit";
            return false;
        }
        return true;
    }

    bool deliverHeader(const std::string_view line) {
        return deliver(handlers_.header, line, "HTTP header callback failed");
    }

    // Handlers may throw; no exception leaves the transfer.
    bool deliver(const HttpDataHandler handler, const std::string_view data, const char* what) {
        if (request_.stop_token.stop_requested()) return false;
        if (handler == nullptr) return true;
        try {
            if (auto handled = handler(data, handlers_.user_data); !handled) {
                callback_error_ = std::move(handled.error());
                return false;
            }
        } catch (const std::exception& error) {
            callback_error_ = concat({what, ": ", error.what()});
            return false;
        } catch (...) {
            callback_error_ = what;
            return false;
        }
        return true;
    }

    // Long enough for any real header; it bounds what a server can make the
    // client buffer before the body's own limit applies.
    static constexpr std::size_t maximum_line_bytes = std::size_t{64} * 1024;

    Connection& connection_;
    const HttpRequest& request_;
    Handlers handlers_;
    std::string buffer_;  // received bytes not yet consumed
    long status_ = 0;
    std::optional<std::uint64_t> content_length_;
    bool transfer_encoded_ = false;
    bool chunked_ = false;
    std::string body_;
    std::string callback_error_;
    std::optional<Failure> failure_;
};

// Asks the proxy for a tunnel to the server's https port.
std::optional<Failure> openTunnel(Connection& connection, const HttpRequest& request, const Url& url) {
    const std::string address = authority(url, true);
    if (auto failure = connection.writeAll(
            {concat({"CONNECT ", address, " HTTP/1.1\r\nHost: ", address, "\r\nUser-Agent: microcodex\r\n\r\n"})})) {
        return failure;
    }
    Transfer tunnel(connection, request, {.body = nullptr, .header = nullptr, .user_data = nullptr});
    if (!tunnel.readHead()) return tunnel.failure().value_or(Failure{.message = "HTTP request interrupted"});
    if (tunnel.status() != 200) {
        return Failure{.message = "CONNECT tunnel failed, response " + std::to_string(tunnel.status())};
    }
    return std::nullopt;
}

}  // namespace

std::expected<HttpResponse, HttpError> performHttpRequest(const HttpRequest& request,
                                                          const HttpDataHandler body_handler,
                                                          const HttpDataHandler header_handler, void* user_data) {
    const auto failed = [&request](const Failure& failure) {
        if (request.stop_token.stop_requested())
            return std::unexpected(HttpError{.message = "HTTP request interrupted"});
        return std::unexpected(
            HttpError{.message = "HTTP request failed: " + failure.message, .retryable = failure.transient});
    };
    const std::optional<Url> url = parseUrl(request.url);
    if (!url) return failed({.message = "URL using bad/illegal format or missing URL"});
    const std::expected<std::optional<Url>, Failure> proxy = proxyFor(*url);
    if (!proxy) return failed(proxy.error());

    Connection connection(request);
    const Url first_hop = proxy->value_or(*url);
    if (auto failure = connection.connect(first_hop.host, first_hop.port)) return failed(*failure);
    if (proxy->has_value() && url->https) {
        if (auto failure = openTunnel(connection, request, *url)) return failed(*failure);
    }
    if (url->https) {
        if (auto failure = connection.startTls(url->host)) return failed(*failure);
    }
    if (auto failure = connection.writeAll({requestHead(request, *url, proxy->has_value()), request.body})) {
        return failed(*failure);
    }

    Transfer transfer(connection, request, {.body = body_handler, .header = header_handler, .user_data = user_data});
    if (transfer.readHead()) transfer.readBody();
    return transfer.result();
}

}  // namespace microcodex

MICROCODEX_SIZE_END
