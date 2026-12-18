// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

// Exercise the real Connection against two resolver stubs. No daemon or
// network timing is involved: setup stays pending until connect returns.
#include <atomic>
#include <cstdio>
#include <semaphore>

#include "net/http.cpp"

using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
std::binary_semaphore entered{0}, release_setup{0}, deallocated{0};
std::atomic<Clock::time_point> fallback_at{};
struct _DNSServiceRef_t {
} query;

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
    alarm(5);  // Fail even if a regression makes connect wait for release_setup.
    const std::string_view mode = argv[1];
    std::stop_source stop;
    std::jthread cancel;
    if (mode == "cancel")
        cancel = std::jthread([&] {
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
    release_setup.release();  // The query must clean up after the request is gone.
    if (!deallocated.try_acquire_for(1s)) return 1;
    const auto fallback = fallback_at.load();
    const auto error = failure ? failure->message : "unexpected success";
    bool ok;
    if (mode == "fallback") {
        ok =
            error == "Could not resolve host: stall.invalid" && fallback >= start + 950ms && fallback <= start + 1700ms;
    } else if (mode == "deadline") {
        ok = error == "Operation timed out after 1000 milliseconds" && fallback == Clock::time_point{} &&
             end >= request_start + 1s && end < start + 850ms;
    } else {
        ok = error == "HTTP request interrupted" && fallback == Clock::time_point{} && end < start + 750ms;
    }
    if (!ok)
        std::fprintf(stderr, "%s after %lld ms; fallback: %s\n", error.c_str(),
                     static_cast<long long>((end - start) / 1ms), fallback == Clock::time_point{} ? "no" : "yes");
    return ok ? 0 : 1;
}
