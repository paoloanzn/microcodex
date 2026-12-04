// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <expected>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "api.h"

namespace microcodex {

// Whether the agent tool of another MicroCodex started this process.
bool isSubAgent();

// Creates the filesystem and command tools used by the first coding agent,
// and the agent tool unless this process is already a sub-agent.
// The tool definitions are immutable. Callers should still avoid
// overlapping filesystem mutations when executing their calls in parallel.
std::vector<std::shared_ptr<const ToolBase>> makeCodingTools();

// Lets the agent tool start new sub-agents on api's current model and effort,
// so they follow /model and /effort. Call it before api's first turn; api must
// outlive every call of the tool. Without it, sub-agents start on MicroCodex's
// defaults.
void connectAgentTool(const CodexApi& api);

struct QuestionOption {
    std::string label;
    std::string description;
};

// One multiple-choice question of the ask_user_question tool. The user can
// always type an answer of their own instead of choosing an option.
struct UserQuestion {
    std::string question;
    std::string header;
    std::vector<QuestionOption> options;
    bool multi_select = false;
};

// Parses the ask_user_question arguments.
std::expected<std::vector<UserQuestion>, std::string> parseUserQuestions(std::string_view arguments);

// The ask_user_question tool. It only checks the questions: the terminal UI
// shows them once the turn ends and sends the answers as the next message.
std::shared_ptr<const ToolBase> makeQuestionTool();

// Provides the model instructions, the global AGENTS.md and the tool set
// common to the terminal agent. Authentication is deliberately left to the
// caller.
CodexApiConfig makeCodingAgentConfig(std::string model);

}  // namespace microcodex
