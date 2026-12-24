// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#include "model-catalog.h"

#include <algorithm>
#include <cstddef>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "concat.h"
#include "context-compaction.h"
#include "http.h"
#include "json.h"
#include "size-policy.h"

MICROCODEX_SIZE_BEGIN

namespace microcodex {

namespace {

constexpr std::size_t default_effective_context_window_percent = 95;
constexpr std::size_t default_auto_compact_percent = 90;
constexpr std::size_t maximum_models_response_bytes = std::size_t{2} * 1024 * 1024;
// The backend lists only the models whose minimal_client_version is at most
// this value, so it is the lowest version that shows every model we support.
// gpt-6.3-astra requires 0.177.0; gpt-6.2-sol and gpt-6.2-astra 0.166.0;
// gpt-6-sol and gpt-6-luna 0.155.0; gpt-6-astra, gpt-6.1-sol and
// gpt-6.1-terra 0.153.0. Verified against openai/codex's bundled model catalog.
constexpr std::string_view models_client_version = "0.177.0";

std::size_t percentage(const std::size_t value, const std::size_t percent) {
    return (value / 100 * percent) + (value % 100 * percent / 100);
}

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
    const std::size_t default_compact_at = percentage(window, default_auto_compact_percent);
    const std::size_t resolved_compact_at =
        std::min<std::size_t>(compact_at.value_or(default_compact_at), default_compact_at);
    if (resolved_compact_at == 0) {
        return std::unexpected(concat({"Model '", name, "' has an invalid compaction limit"}));
    }

    return ModelContextLimits{
        .name = std::move(name),
        .context_window_tokens = window,
        .maximum_context_window_tokens = maximum_window,
        .effective_context_window_percent = usable_percent,
        .effective_context_window_tokens = percentage(window, usable_percent),
        .compact_at_tokens = resolved_compact_at,
    };
}

}  // namespace

std::expected<Provider, std::string> parseProvider(const std::string_view name) {
    for (const auto provider : {Provider::OpenAI, Provider::Anthropic}) {
        if (defaults(provider).name == name) return provider;
    }
    return std::unexpected("Expected provider 'openai' or 'anthropic'");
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
    const Provider provider, const std::string_view responses_endpoint, const std::string_view access_token,
    const std::string_view account_id) {
    // The subscription endpoint does not supply a Codex-style catalog. Keep
    // the adaptive-thinking models and their context windows locally.
    if (provider == Provider::Anthropic) {
        std::vector<ModelContextLimits> models;
        for (const char* name : {"claude-sonnet-4-6", "claude-opus-4-6", "claude-opus-4-7", "claude-opus-4-8"}) {
            models.push_back({name, 1'000'000, 1'000'000, 95, 950'000, 900'000});
        }
        return models;
    }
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

CompactionConfig compactionConfigForModel(const ModelContextLimits& model, const std::size_t retained_context_tokens) {
    return {
        .context_limit_tokens = model.effective_context_window_tokens,
        .compact_at_tokens = model.compact_at_tokens,
        .retained_context_tokens = retained_context_tokens,
    };
}

}  // namespace microcodex

MICROCODEX_SIZE_END
