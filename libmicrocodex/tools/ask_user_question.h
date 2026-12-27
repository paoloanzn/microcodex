// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstddef>
#include <expected>
#include <string>
#include <vector>

#include "libmicrocodex/tools/declaration.h"

namespace microcodex {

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

// One call asks question_1 to question_N.
inline constexpr std::size_t maximum_user_questions = 4;

// Reads the questions of an ask_user_question call. Question N is the flat
// members question_N, header_N, multi_select_N and options_N; options_N
// holds one "Label: description" option per line. Questions left out are
// skipped. Both the tool's adapter and the session, which asks the
// questions, read them with this.
std::expected<std::vector<UserQuestion>, std::string> readUserQuestions(const ToolArguments& arguments);

// Checks the questions and returns the text the model gets back. The
// questions are not shown here: the session asks them once the turn
// ends and sends the answers as the next user message.
std::expected<std::string, std::string> askUserQuestions(const std::vector<UserQuestion>& questions);

}  // namespace microcodex
