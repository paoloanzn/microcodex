// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#include "model-catalog.h"

#include <algorithm>
#include <array>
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

// Keep discovery on the configured origin, including any proxy path prefix.
std::expected<std::string, std::string> modelsEndpoint(const Provider provider, std::string_view endpoint) {
    endpoint = endpoint.substr(0, endpoint.find_first_of("?#"));
    const bool anthropic = provider == Provider::Anthropic;
    const std::string_view path = anthropic ? "/v1/messages" : "/responses";
    if (!endpoint.ends_with(path)) return std::unexpected(concat({"Endpoint does not end with ", path}));
    endpoint.remove_suffix(path.size());
    if (anthropic) return concat({endpoint, "/api/model_selector/cc"});
    return concat({endpoint, "/models?client_version=", models_client_version});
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
        .effective_context_window_tokens = percentage(window, usable_percent),
        .compact_at_tokens = resolved_compact_at,
    };
}

std::expected<std::vector<ModelContextLimits>, std::string> parseOpenAIModels(const std::string_view response) {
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

constexpr unsigned effortBit(const std::string_view level) {
    for (std::size_t i = 0; i < EffortLevels::names.size(); ++i) {
        if (EffortLevels::names[i] == level) return 1U << i;
    }
    return 0;
}

constexpr unsigned anthropic_efforts =
    effortBit("low") | effortBit("medium") | effortBit("high") | effortBit("xhigh") | effortBit("max");

// Keep only the supported levels, not the selector's descriptions or UI metadata.
EffortLevels effortLevels(const std::string_view runtime) {
    const auto levels = json::valueAt(runtime, {"effort_levels"});
    if (!levels) return {.mask = 0};
    const auto entries = json::jsonArrayElements(*levels);
    if (!entries) return {.mask = 0};
    unsigned mask = 0;
    for (const auto entry : *entries) {
        const auto id =
            entry.starts_with('{') ? json::stringAt(entry, {"id"}).value_or("") : json::string(entry).value_or("");
        mask |= effortBit(id);
    }
    return {.mask = mask & anthropic_efforts};
}

ModelContextLimits anthropicModel(std::string name, const std::size_t window, const EffortLevels levels) {
    return {.name = std::move(name),
            .effective_context_window_tokens = percentage(window, default_effective_context_window_percent),
            .compact_at_tokens = percentage(window, default_auto_compact_percent),
            .effort_levels = levels};
}

std::expected<std::vector<ModelContextLimits>, std::string> parseSelector(const std::string_view response) {
    json::Reader selector(response);
    for (const auto surface : selector.array("model_selector_config")) {
        json::Reader config(surface);
        if (config.string("id") != "cc") continue;
        const auto entries = config.array("models");
        // Bound both retained memory and the duplicate checks on a malformed catalog.
        if (entries.size() > 1024) return std::unexpected("Claude Code selector returned too many models");
        std::vector<ModelContextLimits> models;
        models.reserve(entries.size());
        for (const auto element : entries) {
            json::Reader entry(element);
            const auto disabled = entry.optionalValue("disabled").value_or("false");
            if (disabled != "false" && disabled != "null") continue;
            auto name = entry.string("id");
            const auto runtime = entry.value("runtime");
            const auto window = json::Reader(runtime).number("max_input_tokens");
            if (name.empty() || window < 2 || findModelContextLimits(models, name)) continue;
            models.push_back(anthropicModel(std::move(name), window, effortLevels(runtime)));
        }
        if (!models.empty()) return models;
    }
    return std::unexpected("Claude Code selector returned no usable models");
}

}  // namespace

namespace anthropic {

std::vector<ModelContextLimits> fallbackModels() {
    std::vector<ModelContextLimits> models;
    for (const std::string_view name : {defaults(Provider::Anthropic).model, std::string_view("claude-sonnet-5-6"),
                                        std::string_view("claude-haiku-5-5")}) {
        models.push_back(anthropicModel(std::string(name), 1'000'000, {.mask = anthropic_efforts}));
    }
    return models;
}

std::string_view defaultModel(const std::span<const ModelContextLimits> models) {
    // The picker is ordered for display, not by release. Compare major/minor
    // numerically and ignore a trailing date on versioned IDs.
    std::string_view selected = models.empty() ? defaults(Provider::Anthropic).model : models.front().name;
    constexpr std::string_view prefix = "claude-opus-";
    std::pair<unsigned, unsigned> newest{};
    for (const auto& model : models) {
        std::string_view version = model.name;
        if (!version.starts_with(prefix)) continue;
        version.remove_prefix(prefix.size());
        const auto component = [&version] {
            const auto end = version.find('-');
            const auto number = json::unsignedInteger<unsigned>(version.substr(0, end)).value_or(0);
            version.remove_prefix(end == std::string_view::npos ? version.size() : end + 1);
            return number;
        };
        const std::pair release{component(), component()};
        if (release > newest) {
            newest = release;
            selected = model.name;
        }
    }
    return selected;
}

}  // namespace anthropic

EffortLevels supportedEfforts(const Provider provider, const std::string_view model,
                              const std::span<const ModelContextLimits> models) {
    if (provider == Provider::OpenAI) return {};
    if (const auto* limits = findModelContextLimits(models, model)) return limits->effort_levels;
    // Older conversations can refer to a model no longer in the picker.
    if (model.starts_with("claude-haiku-4-5")) return {.mask = 0};
    if (model.ends_with("-4-6")) return {.mask = anthropic_efforts & ~effortBit("xhigh")};
    return {.mask = anthropic_efforts};
}

bool EffortLevels::supports(const std::string_view level) const { return (mask & effortBit(level)) != 0; }

std::string EffortLevels::list() const {
    std::string result;
    for (const auto name : names) {
        if (!supports(name)) continue;
        if (!result.empty()) result += ", ";
        result += name;
    }
    return result;
}

std::expected<void, std::string> EffortLevels::validate(const std::string_view level,
                                                        const std::string_view source) const {
    if (supports(level)) return {};
    if (mask == 0) return std::unexpected(concat({source, ": this model has no adjustable reasoning effort"}));
    const bool missing = level.empty();
    return std::unexpected(concat({source, missing ? " requires an effort value" : ": unsupported reasoning effort '",
                                   level, missing ? "" : "'", " (expected one of: ", list(), ")"}));
}

std::string_view EffortLevels::adjusted(const std::string_view current) const {
    // After a model with no effort control, start again from the default.
    const unsigned target = effortBit(current.empty() ? "medium" : current);
    std::string_view selected;
    for (std::size_t i = 0; i < names.size(); ++i) {
        const unsigned bit = 1U << i;
        if ((mask & bit) == 0) continue;
        // Prefer the closest lower level, or the lowest available if none is lower.
        if (bit > target && !selected.empty()) break;
        selected = names[i];
    }
    return selected;
}

std::expected<Provider, std::string> parseProvider(const std::string_view name) {
    for (const auto provider : {Provider::OpenAI, Provider::Anthropic}) {
        if (defaults(provider).name == name) return provider;
    }
    return std::unexpected("Expected provider 'openai' or 'anthropic'");
}

std::expected<std::vector<ModelContextLimits>, std::string> fetchModelContextLimits(
    // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): distinct values named at the one call site in main.cpp.
    const Provider provider, const std::string_view sampling_endpoint, const std::string_view access_token,
    const std::string_view account_id) {
    TRY(endpoint, modelsEndpoint(provider, sampling_endpoint));
    std::vector<std::string> headers;
    headers.reserve(5);
    headers.push_back(concat({"Authorization: Bearer ", access_token}));
    headers.emplace_back("Accept: application/json");
    if (provider == Provider::Anthropic) {
        headers.emplace_back("anthropic-version: 2023-06-01");
        headers.emplace_back("anthropic-beta: oauth-2025-04-20");
        headers.emplace_back("anthropic-client-platform: claude_code_cli");
    } else {
        headers.emplace_back("originator: codex_cli_rs");
        if (!account_id.empty()) headers.push_back(concat({"ChatGPT-Account-ID: ", account_id}));
    }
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
    return provider == Provider::Anthropic ? parseSelector(response->body) : parseOpenAIModels(response->body);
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
