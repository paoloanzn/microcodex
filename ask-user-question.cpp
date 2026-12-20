// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#include "ask-user-question.h"

#include <cstddef>
#include <expected>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "builtin-tool.h"
#include "concat.h"
#include "size-policy.h"
#include "tool.h"

MICROCODEX_SIZE_BEGIN

namespace {

constexpr std::size_t minimum_options = 2;
constexpr std::size_t maximum_options = 4;
// Well under the terminal UI's 16 KiB tool preview, which must hold the whole
// call for the UI to show the questions.
constexpr std::size_t maximum_question_bytes = std::size_t{8} * 1024;

std::string_view trim(std::string_view text) {
    while (!text.empty() && (text.front() == ' ' || text.front() == '\t')) text.remove_prefix(1);
    while (!text.empty() && (text.back() == ' ' || text.back() == '\t' || text.back() == '\r')) text.remove_suffix(1);
    return text;
}

// One option per line, "Label: description". A line without ": " is a label
// alone, and a leading "- " list marker is dropped.
std::vector<microcodex::QuestionOption> parseOptions(std::string_view text) {
    std::vector<microcodex::QuestionOption> options;
    while (!text.empty()) {
        const std::size_t end = text.find('\n');
        std::string_view line = trim(text.substr(0, end));
        text.remove_prefix(end == std::string_view::npos ? text.size() : end + 1);
        if (line.starts_with("- ")) line = trim(line.substr(2));
        if (line.empty()) continue;
        const std::size_t separator = line.find(": ");
        if (separator == std::string_view::npos) {
            options.push_back({.label = std::string(line), .description = {}});
        } else {
            options.push_back({.label = std::string(trim(line.substr(0, separator))),
                               .description = std::string(trim(line.substr(separator + 2)))});
        }
    }
    return options;
}

}  // namespace

namespace microcodex {

std::expected<std::vector<UserQuestion>, std::string> readUserQuestions(const ToolArguments& arguments) {
    std::vector<UserQuestion> questions;
    for (std::size_t number = 1; number <= maximum_user_questions; ++number) {
        const std::string suffix = "_" + std::to_string(number);
        auto question = arguments.optionalString("question" + suffix);
        if (!question) return std::unexpected(question.error());
        if (question->empty()) continue;
        auto header = arguments.optionalString("header" + suffix);
        auto multi_select = arguments.boolean("multi_select" + suffix, false);
        auto options = arguments.optionalString("options" + suffix);
        if (!header) return std::unexpected(header.error());
        if (!multi_select) return std::unexpected(multi_select.error());
        if (!options) return std::unexpected(options.error());
        questions.push_back({.question = std::move(*question),
                             .header = std::move(*header),
                             .options = parseOptions(*options),
                             .multi_select = *multi_select});
    }
    return questions;
}

std::expected<std::string, std::string> askUserQuestions(const std::vector<UserQuestion>& questions) {
    if (questions.empty()) return std::unexpected("Ask at least one question in question_1");
    std::size_t bytes = 0;
    for (std::size_t index = 0; index < questions.size(); ++index) {
        const UserQuestion& question = questions[index];
        if (question.options.size() < minimum_options || question.options.size() > maximum_options) {
            return std::unexpected(concat(
                {"Give question ", std::to_string(index + 1), " 2 to 4 options, one per line in its options member"}));
        }
        bytes += question.question.size() + question.header.size();
        for (const QuestionOption& option : question.options) {
            bytes += option.label.size() + option.description.size();
        }
    }
    if (bytes > maximum_question_bytes) return std::unexpected("Keep the questions under 8 KiB");
    return "The questions are shown to the user once your turn ends. End your turn now and write nothing more; the "
           "answers arrive as the user's next message.";
}

namespace builtin {
namespace {

Result executeAskUserQuestion(const ToolArguments& arguments, const std::stop_token stop_token) {
    auto questions = readUserQuestions(arguments);
    if (!questions) return std::unexpected(questions.error());
    if (stop_token.stop_requested()) {
        return std::unexpected("Tool execution interrupted");
    }
    auto result = askUserQuestions(*questions);
    if (!result) return std::unexpected(result.error());
    return ToolResult{.output = std::move(*result), .edit = {}};
}

}  // namespace

constexpr Definition ask_user_question_tool{
    .description =
        "Ask the user 1 to 4 multiple-choice questions when you need their decision to continue: an ambiguous "
        "request, a choice between approaches, or a preference. Do not ask what you can find out yourself. "
        "Question N is question_N with its header_N, multi_select_N and options_N; leave out the questions you "
        "do not need. Give each 2 to 4 options, one per line as \"Label: what choosing it means\". The user can "
        "always type another answer. The questions are shown when your turn ends and the answers arrive as the "
        "user's next message, so end your turn right after calling it.",
    .parameters =
        R"({"type":"object","properties":{"question_1":{"type":"string","description":"The full question, ending with a question mark."},"header_1":{"type":"string","description":"A label of at most 12 characters, such as Approach."},"multi_select_1":{"type":"boolean","description":"Whether the user may choose several options. Defaults to false."},"options_1":{"type":"string","description":"2 to 4 options, one per line: \"Label: what choosing it means\"."},"question_2":{"type":"string"},"header_2":{"type":"string"},"multi_select_2":{"type":"boolean"},"options_2":{"type":"string"},"question_3":{"type":"string"},"header_3":{"type":"string"},"multi_select_3":{"type":"boolean"},"options_3":{"type":"string"},"question_4":{"type":"string"},"header_4":{"type":"string"},"multi_select_4":{"type":"boolean"},"options_4":{"type":"string"}},"required":["question_1","header_1","options_1"],"additionalProperties":false})",
    .execute = executeAskUserQuestion,
    .interactive_only = true,
};

}  // namespace builtin

}  // namespace microcodex

MICROCODEX_SIZE_END
