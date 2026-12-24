// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>

namespace microcodex {

enum class HttpMethod : std::uint8_t {
    Get,
    Post,
};

struct HttpRequest {
    HttpMethod method;
    std::string_view url;
    std::span<const std::string> headers;
    std::string_view body;
    long idle_timeout_seconds;
    long total_timeout_seconds;
    std::size_t maximum_response_bytes;
    std::stop_token stop_token;
};

struct HttpResponse {
    long status;
    std::string body;

    [[nodiscard]] bool succeeded() const { return status >= 200 && status < 300; }
};

struct HttpError {
    std::string message;
    bool retryable = false;
    bool too_large = false;
};

using HttpDataHandler = std::expected<void, std::string> (*)(std::string_view data, void* user_data);

// A body handler consumes successful responses as they arrive instead of
// storing them. For HTTP errors the client returns a bounded prefix. Without
// a handler, exceeding maximum_response_bytes fails the request.
std::expected<HttpResponse, HttpError> performHttpRequest(const HttpRequest& request,
                                                          HttpDataHandler body_handler = nullptr,
                                                          HttpDataHandler header_handler = nullptr,
                                                          void* user_data = nullptr);

}  // namespace microcodex
