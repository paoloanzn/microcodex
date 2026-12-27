// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#include "libmicrocodex/model_requests/model_catalog.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstring>
#include <expected>
#include <limits>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "libmicrocodex/error_return.h"
#include "libmicrocodex/http.h"
#include "libmicrocodex/join_and_trim.h"
#include "libmicrocodex/json.h"
#include "libmicrocodex/size_optimization.h"

MICROCODEX_SIZE_BEGIN

namespace microcodex {

namespace {

// Accepted effort values mirror the official Codex client's ReasoningEffort
// set (openai/codex codex-rs/protocol/src/openai_models.rs).
constexpr auto reasoning_effort_values = std::to_array<std::string_view>({
    "none",
    "minimal",
    "low",
    "medium",
    "high",
    "xhigh",
    "max",
    "ultra",
    "persistent",
});

constexpr std::size_t default_effective_context_window_percent = 95;
constexpr std::size_t maximum_models_response_bytes = std::size_t{2} * 1024 * 1024;
// The backend lists only the models whose minimal_client_version is at most
// this value, so it is the lowest version that shows every model we support.
// gpt-6.3-astra requires 0.177.0; gpt-6.2-sol and gpt-6.2-astra 0.166.0;
// gpt-6-sol and gpt-6-luna 0.155.0; gpt-6-astra, gpt-6.1-sol and
// gpt-6.1-terra 0.153.0. Verified against openai/codex's bundled model catalog.
constexpr std::string_view models_client_version = "0.177.0";

std::expected<std::string, std::string> modelsEndpoint(const std::string_view responses_endpoint) {
    const std::size_t suffix = responses_endpoint.find_first_of("?#");
    std::string endpoint(responses_endpoint.substr(0, suffix));
    constexpr std::string_view responses_path = "/responses";
    if (!endpoint.ends_with(responses_path)) {
        return std::unexpected("Responses endpoint does not end with /responses");
    }
    endpoint.resize(endpoint.size() - responses_path.size());
    endpoint += "/models?client_version=";
    endpoint += models_client_version;
    return endpoint;
}

std::string modelsError(const std::string_view body, const long status) {
    std::string message = "Models API returned HTTP " + std::to_string(status);
    if (const auto reason = json::stringAt(body, {"error", "message"})) message += ": " + *reason;
    return message;
}

// Whether the "service_tiers" of a model include the fast one. They are
// optional, so a list that cannot be read counts as none.
bool hasFastTier(const std::string_view model) {
    const auto tiers = json::jsonArrayElements(json::valueAt(model, {"service_tiers"}).value_or("[]"));
    return tiers && std::ranges::any_of(
                        *tiers, [](const auto tier) { return json::stringAt(tier, {"id"}) == fast_service_tier; });
}

std::expected<ModelContextLimits, std::string> parseModelEntry(const std::string_view element) {
    json::Reader entry(element);
    std::string name = entry.string("slug");
    const auto context_window = entry.optionalNumber("context_window");
    const auto maximum_context_window = entry.optionalNumber("max_context_window");
    const auto compact_at = entry.optionalNumber("auto_compact_token_limit");
    const auto effective_percent = entry.optionalNumber("effective_context_window_percent");
    if (entry.failed()) return entry.error();

    const std::size_t window = context_window.value_or(maximum_context_window.value_or(0));
    if (window == 0) return std::unexpected(concat({"Model '", name, "' has no context window"}));
    const std::size_t maximum_window = maximum_context_window.value_or(window);
    const std::size_t usable_percent = effective_percent.value_or(default_effective_context_window_percent);
    if (maximum_window < window || usable_percent == 0 || usable_percent > 100) {
        return std::unexpected(concat({"Model '", name, "' has invalid context limits"}));
    }
    if (percentage(window, ModelContextLimits::usual_compact_at_percent) == 0 || compact_at == 0) {
        return std::unexpected(concat({"Model '", name, "' has an invalid compaction limit"}));
    }

    const bool has_fast_mode = hasFastTier(element);
    return ModelContextLimits{
        .name = std::move(name),
        .context_window_tokens = window,
        .maximum_context_window_tokens = maximum_window,
        .effective_context_window_percent = usable_percent,
        .compact_at_tokens = compact_at.value_or(std::numeric_limits<std::size_t>::max()),
        .has_fast_mode = has_fast_mode,
        .fast_by_default = has_fast_mode && json::stringAt(element, {"default_service_tier"}) == fast_service_tier,
    };
}

}  // namespace

std::span<const std::string_view> reasoningEffortValues() noexcept { return reasoning_effort_values; }

std::string reasoningEffortList() {
    std::string list;
    for (const std::string_view value : reasoning_effort_values) {
        if (!list.empty()) list += ", ";
        list += value;
    }
    return list;
}

std::expected<void, std::string> validateReasoningEffort(const std::string_view effort, const std::string_view source) {
    if (std::ranges::find(reasoning_effort_values, effort) != reasoning_effort_values.end()) return {};
    const bool missing = effort.empty();
    return std::unexpected(concat({source, missing ? " requires an effort value" : ": unsupported reasoning effort '",
                                   effort, missing ? "" : "'", " (expected one of: ", reasoningEffortList(), ")"}));
}

std::expected<std::vector<ModelContextLimits>, std::string> parseModelContextLimits(const std::string_view response) {
    TRY(models_json, json::findJsonMember(response, "models"));
    if (!models_json) return std::unexpected("Models response has no models array");
    TRY(elements, json::jsonArrayElements(*models_json));

    std::vector<ModelContextLimits> models;
    models.reserve(elements.size());
    for (const std::string_view element : elements) {
        TRY(model, parseModelEntry(element));
        models.push_back(std::move(model));
    }
    return models;
}

std::expected<std::vector<ModelContextLimits>, std::string> fetchModelContextLimits(
    // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): distinct values named at the one call site in main.cpp.
    const std::string_view responses_endpoint, const std::string_view access_token, const std::string_view account_id) {
    TRY(endpoint, modelsEndpoint(responses_endpoint));

    std::vector<std::string> headers{
        "Authorization: Bearer " + std::string(access_token),
        "Accept: application/json",
        "originator: codex_cli_rs",
    };
    if (!account_id.empty()) headers.push_back("ChatGPT-Account-ID: " + std::string(account_id));
    auto response = performHttpRequest({
        .method = HttpMethod::Get,
        .url = endpoint,
        .headers = headers,
        .body = {},
        .idle_timeout_seconds = 5,
        .total_timeout_seconds = 5,
        .maximum_response_bytes = maximum_models_response_bytes,
        .stop_token = {},
    });
    if (!response) return std::unexpected("Could not retrieve model context limits: " + response.error().message);
    if (!response->succeeded()) return std::unexpected(modelsError(response->body, response->status));
    return parseModelContextLimits(response->body);
}

const ModelContextLimits* findModelContextLimits(const std::span<const ModelContextLimits> models,
                                                 const std::string_view name) noexcept {
    const auto model =
        std::ranges::find_if(models, [name](const ModelContextLimits& candidate) { return candidate.name == name; });
    return model == models.end() ? nullptr : &*model;
}

}  // namespace microcodex

MICROCODEX_SIZE_END
