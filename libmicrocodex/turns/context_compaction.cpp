// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#include "libmicrocodex/turns/context_compaction.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <expected>
#include <memory>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include "libmicrocodex/conversations/history_items.h"
#include "libmicrocodex/conversations/jsonl_log.h"
#include "libmicrocodex/error_return.h"
#include "libmicrocodex/hooks/discovery.h"
#include "libmicrocodex/join_and_trim.h"
#include "libmicrocodex/model_requests/model_catalog.h"
#include "libmicrocodex/model_requests/response_stream.h"
#include "libmicrocodex/size_optimization.h"
#include "libmicrocodex/turns/codex_api.h"
#include "libmicrocodex/turns/progress_events.h"

MICROCODEX_SIZE_BEGIN

namespace microcodex {

namespace {

// Code and JSON tend to use more tokens per byte than prose. Three bytes per
// token is intentionally conservative and avoids a tokenizer.
constexpr std::size_t bytes_per_token = 3;

// Messages that MicroCodex wrote in the user's name do not count. The compacted
// context already accounts for them.
std::optional<ResponseMessage> userMessage(const std::string_view item) {
    auto message = responseMessage(item).value_or(std::nullopt);
    if (!message || message->role != "user") return std::nullopt;
    const std::string_view text = message->text;
    if (text.starts_with("<conversation_summary>\n") || text.starts_with("<turn_aborted>\n") ||
        text.starts_with("<background_command>\n")) {
        return std::nullopt;
    }
    return message;
}

}  // namespace

std::string summaryRequestItem() {
    return userMessageItem(
        "Summarize the conversation so far for another coding agent that must continue the work. "
        "Be concise and structured. Include the user's goal and constraints, key decisions, files changed, "
        "important findings, unresolved errors and the remaining work. Leave out AGENTS.md instructions, which "
        "that agent also gets. Reply with the summary only.");
}

std::vector<std::string> retainedMessages(const std::span<const std::string> items, const CompactionConfig& config) {
    std::size_t tokens = config.retained_context_tokens;
    // Leave room to work in, also with a small window or an early threshold.
    if (config.compact_at_tokens != 0) tokens = std::min(tokens, config.compact_at_tokens / 3);
    std::size_t budget = tokens * bytes_per_token;

    std::vector<std::string> kept;
    for (std::size_t index = items.size(); index > 0 && budget > 0; --index) {
        const std::string& item = items[index - 1];
        auto message = userMessage(item);
        if (!message) continue;
        if (const std::size_t size = contextBytes(item); size <= budget) {
            kept.push_back(item);
            budget -= size;
        } else {
            message->text.resize(std::min(message->text.size(), budget));
            kept.push_back(userMessageItem(message->text + "\n[Message shortened]"));
            budget = 0;
        }
    }
    std::ranges::reverse(kept);
    return kept;
}

std::vector<std::string> withoutNewestOutputs(const std::span<const std::string> items, const std::size_t tokens) {
    std::vector<std::string> shortened(items.begin(), items.end());
    for (std::size_t index = items.size(); index > 0 && estimateContextTokens(shortened) > tokens; --index) {
        auto output = responseToolOutput(items[index - 1]).value_or(std::nullopt);
        if (!output) continue;
        output->output = "Output exceeded the available model context and was removed";
        shortened[index - 1] = toolOutputItem(*output);
    }
    return shortened;
}

std::size_t estimateContextTokens(const std::span<const std::string> items) {
    std::size_t bytes = 0;
    for (const std::string& item : items) bytes += contextBytes(item);
    return (bytes + bytes_per_token - 1) / bytes_per_token;
}

void applyContextWindow(CompactionConfig& config, const ModelContextLimits& model, const std::size_t requested) {
    const std::size_t window = model.window(requested);
    config.context_limit_tokens = percentage(window, model.effective_context_window_percent);
    // Never zero, which would turn compaction off.
    config.compact_at_tokens = std::max<std::size_t>(
        std::min(model.compact_at_tokens, percentage(window, ModelContextLimits::usual_compact_at_percent)), 1);
}

namespace {

// The server's compacted form of a request's input, or nothing.
std::string compactedItem(std::vector<std::string>& output_items) {
    for (std::string& item : output_items) {
        if (responseItemType(item) == "compaction") return std::move(item);
    }
    return {};
}

}  // namespace

std::expected<std::string, std::string> CodexApi::requestCompaction(const std::span<const std::string> items,
                                                                    const std::stop_token stop_token) {
    for (bool on_server = server_compaction_;; on_server = false) {
        TRY(body, buildRequestBody(items, on_server ? std::string(compaction_trigger_item) : summaryRequestItem()));
        ModelResponse received;
        const auto completed = performRequest(body, stop_token, {}, false, received);
        if (completed) {
            const std::string& summary = received.response.text;
            if (!on_server && !summary.empty()) return summaryItem(summary);
            std::string item = compactedItem(received.output_items);
            if (!item.empty()) return item;
        }
        const std::string error = completed ? "Compaction returned no result" : completed.error();
        // A summary of the same input would meet these errors again.
        if (!on_server || stop_token.stop_requested() || isContextLimitError(error) ||
            error.starts_with("HTTP request failed: ") || error.starts_with("Codex API returned HTTP 429")) {
            return std::unexpected(error);
        }
        server_compaction_ = !completed && !error.starts_with("Codex API returned HTTP 4");
        emitEvent(CodexEventType::Notice, {}, concat({"Compacting with a text summary instead: ", error}));
    }
}

std::expected<void, std::string> CodexApi::compactContext(const std::stop_token stop_token, std::size_t& turn_start,
                                                          std::size_t cut, const Compaction reason) {
    context_tokens_ = contextTokens();
    const auto due = [&] { return reason != Compaction::Check || config_.compaction.needed(context_tokens_); };
    if (background_ && (due() || background_->done)) {
        {
            // It is needed now, so an interrupt stops it too.
            const std::stop_callback interrupt(stop_token, [this] { background_->thread.request_stop(); });
            background_->thread.join();
        }
        const auto finished = std::move(background_);
        turn_record_.new_tokens += finished->received.response.new_tokens;
        std::string item = compactedItem(finished->received.output_items);
        if (!item.empty()) {
            const std::size_t suffix = context_.items.size() - cut;
            TRY_VOID(installCompaction(std::move(item), finished->cut, turn_start, stop_token));
            cut = context_.items.size() - suffix;
            context_tokens_ = contextTokens();
            if (reason == Compaction::Manual || cut <= context_.head) return {};
        }
    }
    if (!due()) return {};
    if (cut <= context_.head) {
        // Nothing is left to compact, so let the request go ahead. If it does
        // not fit, its error comes back here as an Overflow.
        if (reason == Compaction::Check) return {};
        return std::unexpected("Could not compact context: There are no completed turns to compact");
    }

    const auto items = std::span<const std::string>(context_.items).first(cut);
    std::expected<std::string, std::string> item;
    if (reason != Compaction::Overflow) item = requestCompaction(items, stop_token);
    if (reason == Compaction::Overflow || (!item && isContextLimitError(item.error()))) {
        // The input is known not to fit, so also allow for a low estimate. The
        // server's count does not help here: what is left out is estimated.
        const std::size_t limit =
            std::min(config_.compaction.context_limit_tokens, estimateContextTokens(items) / 4 * 3);
        item = requestCompaction(withoutNewestOutputs(items, limit), stop_token);
    }
    if (!item) return std::unexpected(std::move(item.error()));
    return installCompaction(std::move(*item), cut, turn_start, stop_token);
}

std::expected<void, std::string> CodexApi::installCompaction(std::string item, const std::size_t cut,
                                                             std::size_t& turn_start,
                                                             const std::stop_token& stop_token) {
    const auto compacted = std::span(context_.items).first(cut);
    Context next{.items = retainedMessages(compacted, config_.compaction),
                 .skipped_items = context_.skipped_items + cut - context_.head,
                 .compaction_generation = context_.compaction_generation + 1,
                 .turn_state = context_.turn_state,
                 .turn_number = context_.turn_number};
    next.items.push_back(std::move(item));
    next.head = next.items.size();
    for (const TurnBoundary& turn : context_.completed_turns) {
        if (turn.end <= cut) {
            next.skipped_items = cut - turn.end;
        } else {
            next.completed_turns.push_back({.number = turn.number, .end = turn.end - cut + next.head});
        }
    }

    const bool in_running_turn = cut > turn_start;
    if (conversation_file_) {
        const std::uint64_t saved = conversation_file_->turnCount();
        CompactionCheckpoint checkpoint{
            .generation = next.compaction_generation,
            .through_turn = in_running_turn ? saved + 1 : saved,
            .keep_from_turn = next.completed_turns.empty() ? saved + 1 : next.completed_turns.front().number,
            .skip_items = next.skipped_items,
            .items = std::move(next.items),
        };
        TRY_VOID(conversation_file_->appendCheckpoint(checkpoint));
        next.items = std::move(checkpoint.items);
    }

    for (std::string& kept : std::span(context_.items).subspan(cut)) next.items.push_back(std::move(kept));
    if (in_running_turn) {
        for (std::string& moved : compacted.subspan(turn_start)) compacted_turn_items_.push_back(std::move(moved));
        if (!context_before_turn_) {
            context_.shorten(turn_start);
            context_before_turn_ = std::move(context_);
        }
    }
    turn_start = std::max(turn_start, cut) - cut + next.head;
    context_ = std::move(next);

    if (!hooks_.configured()) return {};
    auto reason = hooks_.run(hookTurn({}, stop_token), {.name = HookKind::SessionStart, .text = "compact"});
    if (!reason.empty()) return std::unexpected(std::move(reason));
    return {};
}

void CodexApi::restoreContext(const std::size_t turn_start) {
    // A background result still applies if it covers none of the turn.
    if (background_ && background_->cut > turn_start) background_.reset();
    if (context_before_turn_) {
        context_before_turn_->compaction_generation = context_.compaction_generation;
        context_ = std::move(*context_before_turn_);
    } else {
        context_.shorten(turn_start);
    }
    context_.background_tried = background_ != nullptr;
    --context_.turn_number;
}

void CodexApi::compactInBackground() {
    const std::size_t cut = context_.items.size();
    if (background_ || context_.background_tried || !server_compaction_ || cut <= context_.head ||
        !config_.compaction.backgroundDue(contextTokens())) {
        return;
    }
    auto body = buildRequestBody(context_.items, compaction_trigger_item);
    if (!body) return;
    context_.background_tried = true;
    background_ = std::make_unique<BackgroundCompaction>(cut, config_.endpoint, requestHeaders(), std::move(*body));
    // A failure is not reported or retried: compactContext() makes its own
    // request once the context has to be compacted.
    const auto run = [task = background_.get(), timeout = config_.idle_timeout_seconds](const std::stop_token& stop) {
        const auto completed = streamModelResponse({.endpoint = task->endpoint,
                                                    .headers = task->headers,
                                                    .body = task->body,
                                                    .idle_timeout_seconds = timeout,
                                                    .stop_token = stop},
                                                   task->received);
        static_cast<void>(completed);
        task->done = true;
    };
    try {
        background_->thread = std::jthread(run);
    } catch (const std::system_error&) {
        background_.reset();
    }
}

}  // namespace microcodex

MICROCODEX_SIZE_END
