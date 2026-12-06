#!/bin/sh

prompt_home=$TEST_WORKDIR/prompt-home
write_test_credentials "$prompt_home" || exit 1
mkdir -p "$prompt_home/skills/test-skill" || exit 1
cat > "$prompt_home/skills/test-skill/SKILL.md" <<'EOF'
---
name: test-skill
description: Test shared Codex skill discovery.
---

# Test skill
EOF

expect_process "T2.1: prompt arguments and model produce streamed text" 0 \
    run_with_mock text env CODEX_HOME="$prompt_home" PATH="$TEST_BIN_DIR:$PATH" \
        microcodex --model test-model Say hello from two arguments <<'STDOUT' 3<<'STDERR'
Hello, world!
STDOUT
STDERR

expect_process "T2.2: API errors reach stderr and fail the command" 1 \
    run_with_mock http-error env CODEX_HOME="$prompt_home" PATH="$TEST_BIN_DIR:$PATH" \
        microcodex trigger-error <<'STDOUT' 3<<'STDERR'
STDOUT
Agent failed: Codex API returned HTTP 429: rate limited
STDERR

expect_process "T2.3: no --model sends the GPT-6.2 default" 0 \
    run_with_mock default-model env CODEX_HOME="$prompt_home" PATH="$TEST_BIN_DIR:$PATH" \
        microcodex Say hello with the default model <<'STDOUT' 3<<'STDERR'
Hello from the default model!
STDOUT
STDERR

expect_process "T2.4: --effort high reaches the request body" 0 \
    run_with_mock effort env CODEX_HOME="$prompt_home" PATH="$TEST_BIN_DIR:$PATH" \
        microcodex --effort high Say hello with high effort <<'STDOUT' 3<<'STDERR'
Hello, world!
STDOUT
STDERR

expect_process "T2.5: MICROCODEX_EFFORT reaches the request body" 0 \
    run_with_mock effort-env env CODEX_HOME="$prompt_home" MICROCODEX_EFFORT=low PATH="$TEST_BIN_DIR:$PATH" \
        microcodex Say hello with env effort <<'STDOUT' 3<<'STDERR'
Hello, world!
STDOUT
STDERR

expect_process "T2.6: --effort persistent sends the Responses API 'disabled' value" 0 \
    run_with_mock effort-persistent env CODEX_HOME="$prompt_home" PATH="$TEST_BIN_DIR:$PATH" \
        microcodex --effort persistent Say hello with persistent effort <<'STDOUT' 3<<'STDERR'
Hello, world!
STDOUT
STDERR

expect_process "T2.10: --effort ultra sends the model wire top 'max'" 0 \
    run_with_mock effort-ultra env CODEX_HOME="$prompt_home" PATH="$TEST_BIN_DIR:$PATH" \
        microcodex --effort ultra Say hello with ultra effort <<'STDOUT' 3<<'STDERR'
Hello, world!
STDOUT
STDERR

expect_process "T2.7: an invalid MICROCODEX_EFFORT fails with a clear error" 1 \
    env CODEX_HOME="$prompt_home" MICROCODEX_EFFORT=turbo PATH="$TEST_BIN_DIR:$PATH" \
        microcodex Say hello <<'STDOUT' 3<<'STDERR'
STDOUT
MICROCODEX_EFFORT: unsupported reasoning effort 'turbo' (expected one of: none, minimal, low, medium, high, xhigh, max, ultra, persistent)
STDERR

expect_process "T2.8: an empty MICROCODEX_EFFORT fails with a clear error" 1 \
    env CODEX_HOME="$prompt_home" MICROCODEX_EFFORT= PATH="$TEST_BIN_DIR:$PATH" \
        microcodex Say hello <<'STDOUT' 3<<'STDERR'
STDOUT
MICROCODEX_EFFORT requires an effort value (expected one of: none, minimal, low, medium, high, xhigh, max, ultra, persistent)
STDERR

expect_process "T2.9: --effort wins over MICROCODEX_EFFORT" 0 \
    run_with_mock effort env CODEX_HOME="$prompt_home" MICROCODEX_EFFORT=low PATH="$TEST_BIN_DIR:$PATH" \
        microcodex --effort high Say hello with high effort <<'STDOUT' 3<<'STDERR'
Hello, world!
STDOUT
STDERR

agents_home=$TEST_WORKDIR/agents-home
write_test_credentials "$agents_home" || exit 1
printf '\n  Answer tersely.\n\n' > "$agents_home/AGENTS.md" || exit 1

expect_process "T2.11: the global AGENTS.md is sent before the prompt" 0 \
    run_with_mock agents-md env CODEX_HOME="$agents_home" PATH="$TEST_BIN_DIR:$PATH" \
        microcodex Follow the global instructions <<'STDOUT' 3<<'STDERR'
Instructions received
STDOUT
STDERR

set -- "$agents_home"/conversations/*.jsonl
[ "$#" -eq 1 ] && [ -f "$1" ] || exit 1

expect_process "T2.12: the global AGENTS.md is not saved with the conversation" 0 \
    env CODEX_HOME="$agents_home" PATH="$TEST_BIN_DIR:$PATH" \
        microcodex show "$(basename "$1" .jsonl)" <<'STDOUT' 3<<'STDERR'
user: Follow the global instructions
assistant: Instructions received
STDOUT
STDERR

override_home=$TEST_WORKDIR/override-home
write_test_credentials "$override_home" || exit 1
printf 'Ignored global rule.\n' > "$override_home/AGENTS.md" || exit 1
{ printf 'Override rule.\n' && head -c 39985 /dev/zero | tr '\0' x; } > "$override_home/AGENTS.override.md" || exit 1

expect_process "T2.13: AGENTS.override.md wins and is cut at 32 KiB with a note" 0 \
    run_with_mock agents-md-override env CODEX_HOME="$override_home" PATH="$TEST_BIN_DIR:$PATH" \
        microcodex Follow the override <<'STDOUT' 3<<'STDERR'
Instructions received
STDOUT
STDERR

# HTTP transport details the default replies do not exercise.
transport_home=$TEST_WORKDIR/transport-home
write_test_credentials "$transport_home" || exit 1

expect_process "T2.14: a chunked reply whose coding is spelled Chunked is decoded" 0 \
    run_with_mock chunked-mixed-case env CODEX_HOME="$transport_home" PATH="$TEST_BIN_DIR:$PATH" \
        microcodex --model test-model Reply in chunks <<'STDOUT' 3<<'STDERR'
Hello in chunks
STDOUT
STDERR

expect_process "T2.15: a response header line over 64 KiB fails the request" 1 \
    run_with_mock long-header-line env CODEX_HOME="$transport_home" PATH="$TEST_BIN_DIR:$PATH" \
        microcodex --model test-model Send a huge header <<'STDOUT' 3<<'STDERR'
STDOUT
Agent failed: HTTP request failed: Response line exceeds 65536 bytes
STDERR

# Containers without IPv6 have no ::1 to listen on; skip the case there.
if "$RUBY" -rsocket -e 'TCPServer.new("::1", 0).close' 2>/dev/null; then
    expect_process "T2.16: an IPv6 endpoint on a non-default port sends Host [::1]:PORT" 0 \
        run_with_mock ipv6-host env CODEX_HOME="$transport_home" PATH="$TEST_BIN_DIR:$PATH" \
            microcodex --model test-model Connect over IPv6 <<'STDOUT' 3<<'STDERR'
Hello over IPv6
STDOUT
STDERR
fi

# macOS resolves localhost. to loopback in both families, without external DNS.
if [ "$(uname -s)" = Darwin ]; then
    expect_process "T2.17: a hostname can reach an IPv4-only listener" 0 \
        run_with_mock hostname-v4 env CODEX_HOME="$transport_home" PATH="$TEST_BIN_DIR:$PATH" \
            microcodex --model test-model Connect by name <<'STDOUT' 3<<'STDERR'
Hello by name
STDOUT
STDERR
    if "$RUBY" -rsocket -e 'TCPServer.new("::1", 0).close' 2>/dev/null; then
        expect_process "T2.18: a hostname can reach an IPv6-only listener" 0 \
            run_with_mock hostname-v6 env CODEX_HOME="$transport_home" PATH="$TEST_BIN_DIR:$PATH" \
                microcodex --model test-model Connect by name <<'STDOUT' 3<<'STDERR'
Hello by name
STDOUT
STDERR
    fi

    # Exercise the real Connection against two resolver stubs. No daemon or
    # network timing is involved: setup stays pending until connect returns.
    dns_stall=$TEST_WORKDIR/dns-stall
    "${CXX:-clang++}" -std=c++23 -Os -Wl,-dead_strip -isysroot "$(xcrun --show-sdk-path)" \
        -I"$ROOT_DIR" -isystem "$ROOT_DIR/vendor/bearssl/inc" -x c++ - -o "$dns_stall" <<'CPP' || exit 1
#include "http.cpp"
#include <atomic>
#include <cstdio>
#include <semaphore>

using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
std::binary_semaphore entered{0}, release_setup{0}, deallocated{0};
std::atomic<Clock::time_point> fallback_at{};
struct _DNSServiceRef_t {} query;

DNSServiceErrorType DNSServiceGetAddrInfo(DNSServiceRef* ref, DNSServiceFlags, uint32_t, DNSServiceProtocol,
                                          const char*, DNSServiceGetAddrInfoReply, void*) {
    entered.release();
    release_setup.acquire();
    *ref = &query;
    return kDNSServiceErr_NoError;
}
int DNSServiceRefSockFD(DNSServiceRef) { return -1; }
void DNSServiceRefDeallocate(DNSServiceRef) { deallocated.release(); }
int getaddrinfo(const char*, const char*, const addrinfo*, addrinfo**) {
    fallback_at = Clock::now();
    return EAI_NONAME;
}

int main(int, char** argv) {
    alarm(5); // Fail even if a regression makes connect wait for release_setup.
    const std::string_view mode = argv[1];
    std::stop_source stop;
    std::jthread cancel;
    if (mode == "cancel") cancel = std::jthread([&] {
        entered.acquire();
        std::this_thread::sleep_for(100ms);
        stop.request_stop();
    });
    const auto request_start = Clock::now();
    Clock::time_point start;
    auto failure = [&] {
        microcodex::HttpRequest request{.total_timeout_seconds = mode == "deadline" ? 1 : 0,
                                        .stop_token = stop.get_token()};
        microcodex::Connection connection(request);
        // Give a one-second request only ~350 ms of DNS budget remaining.
        if (mode == "deadline") std::this_thread::sleep_until(request_start + 650ms);
        start = Clock::now();
        return connection.connect("stall.invalid", "443");
    }();
    const auto end = Clock::now();
    release_setup.release(); // The query must clean up after the request is gone.
    if (!deallocated.try_acquire_for(1s)) return 1;
    const auto fallback = fallback_at.load();
    const auto error = failure ? failure->message : "unexpected success";
    bool ok;
    if (mode == "fallback") {
        ok = error == "Could not resolve host: stall.invalid" && fallback >= start + 950ms && fallback <= start + 1700ms;
    } else if (mode == "deadline") {
        ok = error == "Operation timed out after 1000 milliseconds" && fallback == Clock::time_point{} &&
             end >= request_start + 1s && end < start + 850ms;
    } else {
        ok = error == "HTTP request interrupted" && fallback == Clock::time_point{} && end < start + 750ms;
    }
    if (!ok) std::fprintf(stderr, "%s after %lld ms; fallback: %s\n", error.c_str(),
                          static_cast<long long>((end - start) / 1ms), fallback == Clock::time_point{} ? "no" : "yes");
    return ok ? 0 : 1;
}
CPP
    expect_process "T2.19: cancellation returns while DNS setup is pending" 0 \
        "$dns_stall" cancel </dev/null 3</dev/null
    expect_process "T2.20: the remaining total timeout wins over stalled DNS setup" 0 \
        "$dns_stall" deadline </dev/null 3</dev/null
    expect_process "T2.21: the resolver fallback starts after one second of stalled setup" 0 \
        "$dns_stall" fallback </dev/null 3</dev/null
fi
