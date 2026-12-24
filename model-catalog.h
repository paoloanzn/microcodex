// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <array>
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
    std::string_view instruction_file;
    std::string_view instruction_override;
};

inline constexpr ProviderDefaults openai_defaults{.name = "openai",
                                                  .model = "gpt-6.3-astra",
                                                  .endpoint = "https://chatgpt.com/backend-api/codex/responses",
                                                  .home_variable = "CODEX_HOME",
                                                  .home_folder = ".codex",
                                                  .instruction_file = "AGENTS.md",
                                                  .instruction_override = "AGENTS.override.md"};
inline constexpr ProviderDefaults anthropic_defaults{.name = "anthropic",
                                                     .model = "claude-opus-5-6",
                                                     .endpoint = "https://api.anthropic.com/v1/messages?beta=true",
                                                     .home_variable = "CLAUDE_CONFIG_DIR",
                                                     .home_folder = ".claude",
                                                     .instruction_file = "CLAUDE.md",
                                                     .instruction_override = {}};

constexpr const ProviderDefaults& defaults(const Provider provider) {
    return provider == Provider::Anthropic ? anthropic_defaults : openai_defaults;
}

std::expected<Provider, std::string> parseProvider(std::string_view name);

// One bit per user-facing effort, in picker order. OpenAI accepts the whole
// list; Anthropic's selector supplies a subset of its native levels per model.
struct EffortLevels {
    static constexpr auto names = std::to_array<std::string_view>(
        {"none", "minimal", "low", "medium", "high", "xhigh", "max", "ultra", "persistent"});
    unsigned mask = ~0U;

    [[nodiscard]] bool supports(std::string_view level) const;
    [[nodiscard]] std::string list() const;
    [[nodiscard]] std::expected<void, std::string> validate(std::string_view level, std::string_view source) const;
    // Only for implicit defaults and model changes, never explicit inputs.
    [[nodiscard]] std::string_view adjusted(std::string_view current) const;
};

struct ModelContextLimits {
    std::string name;
    std::size_t effective_context_window_tokens;
    std::size_t compact_at_tokens;
    EffortLevels effort_levels{};
};

EffortLevels supportedEfforts(Provider provider, std::string_view model = {},
                              std::span<const ModelContextLimits> models = {});

namespace anthropic {
std::vector<ModelContextLimits> fallbackModels();
std::string_view defaultModel(std::span<const ModelContextLimits> models);
}  // namespace anthropic

std::expected<std::vector<ModelContextLimits>, std::string> fetchModelContextLimits(Provider provider,
                                                                                    std::string_view sampling_endpoint,
                                                                                    std::string_view access_token,
                                                                                    std::string_view account_id);
const ModelContextLimits* findModelContextLimits(std::span<const ModelContextLimits> models,
                                                 std::string_view name) noexcept;
CompactionConfig compactionConfigForModel(const ModelContextLimits& model, std::size_t retained_context_tokens);

}  // namespace microcodex
