// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace microcodex {

// What the headers of a model request say.
struct ModelRequestHeaders {
    std::string_view access_token;
    std::string_view account_id;
    std::string_view session_id;
    // How many turns the session had before this one.
    std::uint64_t earlier_turns;
    // Keeps a turn's requests on the server that has its prompt cached. Empty
    // for the first request of a turn.
    std::string_view turn_state;
};
std::vector<std::string> modelRequestHeaders(const ModelRequestHeaders& request);

// What the body of a model request says. The input is the user instructions,
// then `items`, then `final_item`. The first and the last may be empty.
struct ModelRequestBody {
    std::string_view model;
    std::string_view instructions;
    std::string_view user_instructions_item;
    std::span<const std::string> items;
    std::string_view final_item;
    // The definitions of the tools as elements of a JSON array.
    std::string_view tools;
    bool may_call_tools;
    // As the user named it.
    std::string_view reasoning_effort;
    bool fast_mode;
    std::string_view session_id;
    std::string_view installation_id;
    std::uint64_t compaction_generation;
};
std::string modelRequestBody(const ModelRequestBody& request);

// The text of the AGENTS.md files as an input item, wrapped the way the model
// expects user instructions. Empty without a text.
std::string userInstructionsItem(std::string_view text);

}  // namespace microcodex
