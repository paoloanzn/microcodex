// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#include "libmicrocodex/model_requests/request_body.h"

#include <cstddef>
#include <initializer_list>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "libmicrocodex/conversations/history_items.h"
#include "libmicrocodex/join_and_trim.h"
#include "libmicrocodex/json.h"
#include "libmicrocodex/model_requests/model_catalog.h"
#include "libmicrocodex/size_optimization.h"

MICROCODEX_SIZE_BEGIN

namespace microcodex {

namespace {

// Wire value for the reasoning effort. The configuration keeps the value the
// user chose, so it can be shown back to them, and only the request carries
// the mapped one. The Responses API calls "persistent" "disabled". "ultra" is
// not a sampling effort of its own: Codex uses it to also run sub-agents, and
// sends the model's highest single-agent effort. MicroCodex has no sub-agents,
// so "ultra" is an alias for "max", which every GPT-6 model supports.
std::string_view wireReasoningEffort(const std::string_view effort) {
    if (effort == "persistent") return "disabled";
    if (effort == "ultra") return "max";
    return effort;
}

// Appends leading_item, the input items, then final_item as JSON array
// elements. Empty leading and final items are skipped.
void appendInputItems(std::string& body, const std::string_view leading_item, const std::span<const std::string> items,
                      const std::string_view final_item) {
    const std::size_t start = body.size();
    const auto append = [&body, start](const std::string_view item) {
        if (body.size() != start) body += ',';
        body += item;
    };
    if (!leading_item.empty()) append(leading_item);
    for (const std::string& item : items) append(item);
    if (!final_item.empty()) append(final_item);
}

}  // namespace

std::vector<std::string> modelRequestHeaders(const ModelRequestHeaders& request) {
    const std::string window = concat({request.session_id, ":", std::to_string(request.earlier_turns)});
    std::vector<std::string> headers;
    for (const auto& [name, value] : std::initializer_list<std::pair<std::string_view, std::string_view>>{
             {"Authorization: Bearer ", request.access_token},
             {"Content-Type: ", "application/json"},
             {"Accept: ", "text/event-stream"},
             {"originator: ", "codex_cli_rs"},
             {"x-codex-beta-features: ", "remote_compaction_v2"},
             {"session-id: ", request.session_id},
             {"thread-id: ", request.session_id},
             {"x-client-request-id: ", request.session_id},
             {"x-codex-window-id: ", window},
             {"ChatGPT-Account-ID: ", request.account_id},
             {"x-codex-turn-state: ", request.turn_state},
         }) {
        if (!value.empty()) headers.push_back(concat({name, value}));
    }
    return headers;
}

std::string modelRequestBody(const ModelRequestBody& request) {
    std::string body;
    json::append(body, R"({"model":$,"instructions":$,"input":[)", request.model, request.instructions);
    appendInputItems(body, request.user_instructions_item, request.items, request.final_item);
    body += R"(],"tools":[)";
    body += request.tools;
    body += request.may_call_tools ? R"(],"tool_choice":"auto")" : R"(],"tool_choice":"none")";
    json::append(body,
                 R"(,"parallel_tool_calls":true,"reasoning":{"effort":$},"service_tier":$,"store":false,"stream":true,)"
                 R"("include":["reasoning.encrypted_content"],"prompt_cache_key":$,)"
                 R"("client_metadata":{"x-codex-installation-id":$,"session_id":$,"thread_id":$,)"
                 R"("x-codex-window-id":$}})",
                 wireReasoningEffort(request.reasoning_effort),
                 json::OmitIfEmpty{request.fast_mode ? fast_service_tier : ""}, request.session_id,
                 request.installation_id, request.session_id, request.session_id,
                 concat({request.session_id, ":", std::to_string(request.compaction_generation)}));
    return body;
}

std::string userInstructionsItem(const std::string_view text) {
    if (text.empty()) return {};
    return userMessageItem(concat({"# AGENTS.md instructions\n\n<INSTRUCTIONS>\n", text, "\n</INSTRUCTIONS>"}));
}

}  // namespace microcodex

MICROCODEX_SIZE_END
