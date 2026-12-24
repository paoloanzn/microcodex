// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstddef>
#include <expected>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace microcodex {

struct CompactionConfig;

// A session's protocol is fixed before loading credentials. Model names are
// opaque, including on custom endpoints.
enum class Provider : unsigned char { OpenAI, Anthropic };

struct ProviderDefaults {
    std::string_view name;
    std::string_view model;
    std::string_view endpoint;
    const char* home_variable;
    std::string_view home_folder;
};

constexpr ProviderDefaults defaults(const Provider provider) {
    if (provider == Provider::Anthropic) {
        return {.name = "anthropic",
                .model = "claude-sonnet-4-6",
                .endpoint = "https://api.anthropic.com/v1/messages?beta=true",
                .home_variable = "CLAUDE_CONFIG_DIR",
                .home_folder = ".claude"};
    }
    return {.name = "openai",
            .model = "gpt-6.3-astra",
            .endpoint = "https://chatgpt.com/backend-api/codex/responses",
            .home_variable = "CODEX_HOME",
            .home_folder = ".codex"};
}

std::expected<Provider, std::string> parseProvider(std::string_view name);

struct ModelContextLimits {
    std::string name;
    std::size_t context_window_tokens;
    std::size_t maximum_context_window_tokens;
    std::size_t effective_context_window_percent;
    std::size_t effective_context_window_tokens;
    std::size_t compact_at_tokens;
};

std::expected<std::vector<ModelContextLimits>, std::string> parseModelContextLimits(std::string_view response);
std::expected<std::vector<ModelContextLimits>, std::string> fetchModelContextLimits(Provider provider,
                                                                                    std::string_view responses_endpoint,
                                                                                    std::string_view access_token,
                                                                                    std::string_view account_id);
const ModelContextLimits* findModelContextLimits(std::span<const ModelContextLimits> models,
                                                 std::string_view name) noexcept;
CompactionConfig compactionConfigForModel(const ModelContextLimits& model, std::size_t retained_context_tokens);

}  // namespace microcodex
