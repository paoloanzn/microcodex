// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstddef>
#include <expected>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

#include "libmicrocodex/conversations/history_items.h"

namespace microcodex {

struct CodexApiResponse {
    std::string text;
    // All tool calls executed across the sampling rounds of this turn.
    std::vector<CodexToolCall> tool_calls;
    std::size_t input_tokens = 0;
    // The input that was not in the server's prompt cache, and the output.
    std::size_t new_tokens = 0;
    // The server ended the response but not the turn: it wants another request.
    bool unfinished = false;
};

// Everything a request brought back.
struct ModelResponse {
    CodexApiResponse response;
    // The complete response items, as the server sent them.
    std::vector<std::string> output_items;
    std::string turn_state;
};

struct ModelRequest {
    std::string_view endpoint;
    // The first one is the access token's. See modelRequestHeaders().
    std::vector<std::string> headers;
    std::string_view body;
    long idle_timeout_seconds;
    std::stop_token stop_token;
};

// Receives the text of the answer while it arrives.
struct TextListener {
    void (*receive)(const void* context, std::string_view text) = nullptr;
    // The reply was cut by `error`, and what comes next is a new one.
    void (*restart)(const void* context, std::string_view error) = nullptr;
    const void* context = nullptr;
};

// Sends a request once and reads the response it streams. `received` is only
// set when the response is complete.
std::expected<void, std::string> streamModelResponse(const ModelRequest& request, ModelResponse& received);

// The same, but tries again after a failure that may pass, and renews the login
// once when the server refuses the access token, which replaces
// `access_token`. `received` is what the model sent, also when the request
// fails after part of it: then it is from the last attempt that got any.
std::expected<void, std::string> streamModelResponse(ModelRequest request, std::string& access_token,
                                                     std::string_view account_id, TextListener listener,
                                                     ModelResponse& received);

// Whether an error says that the request did not fit in the context window.
bool isContextLimitError(std::string_view error);
// Remote/transport failures (HTTP 5xx, connection and transfer errors) and
// rate and usage limits are resumable like interruptions: the turn keeps whatever
// partial output arrived before the failure, gains a <turn_aborted>
// marker, and the user can continue from there. Other 4xx responses and
// terminal stream verdicts stay transactional.
bool isResumableError(std::string_view error);

}  // namespace microcodex
