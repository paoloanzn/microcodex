// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#include "libmicrocodex/tools/ask_user_question.h"

#include <array>
#include <cstddef>
#include <expected>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "libmicrocodex/error_return.h"
#include "libmicrocodex/join_and_trim.h"
#include "libmicrocodex/size_optimization.h"
#include "libmicrocodex/tools/argument_schema.h"
#include "libmicrocodex/tools/declaration.h"
#include "libmicrocodex/tools/registration.h"

MICROCODEX_SIZE_BEGIN

namespace microcodex {

namespace {

constexpr std::size_t minimum_options = 2;
constexpr std::size_t maximum_options = 4;
// Far more than questions a user can read at a glance need.
constexpr std::size_t maximum_question_bytes = std::size_t{8} * 1024;

// One option per line, "Label: description". A line without ": " is a label
// alone, and a leading "- " list marker is dropped.
std::vector<QuestionOption> parseOptions(std::string_view text) {
    std::vector<QuestionOption> options;
    while (!text.empty()) {
        const std::size_t end = text.find('\n');
        std::string_view line = trimLine(text.substr(0, end));
        text.remove_prefix(end == std::string_view::npos ? text.size() : end + 1);
        if (line.starts_with("- ")) line = trimLine(line.substr(2));
        if (line.empty()) continue;
        const std::size_t separator = line.find(": ");
        if (separator == std::string_view::npos) {
            options.push_back({.label = std::string(line), .description = {}});
        } else {
            options.push_back({.label = std::string(trimLine(line.substr(0, separator))),
                               .description = std::string(trimLine(line.substr(separator + 2)))});
        }
    }
    return options;
}

}  // namespace

std::expected<std::vector<UserQuestion>, std::string> readUserQuestions(const ToolArguments& arguments) {
    std::vector<UserQuestion> questions;
    for (std::size_t number = 1; number <= maximum_user_questions; ++number) {
        const std::string suffix = "_" + std::to_string(number);
        TRY(question, arguments.optionalString("question" + suffix));
        if (question.empty()) continue;
        TRY(header, arguments.optionalString("header" + suffix));
        TRY(multi_select, arguments.boolean("multi_select" + suffix, false));
        TRY(options, arguments.optionalString("options" + suffix));
        questions.push_back({.question = std::move(question),
                             .header = std::move(header),
                             .options = parseOptions(options),
                             .multi_select = multi_select});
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

constexpr Parameter optionalChoice(const std::string_view name, const std::string_view description = {}) {
    return {.name = name, .type = Parameter::Type::Flag, .description = description, .required = false};
}

// Only the first question is required and described.
constexpr std::array ask_user_question_parameters{
    text("question_1", "The full question, ending with a question mark."),
    text("header_1", "A label of at most 12 characters, such as Approach."),
    optionalChoice("multi_select_1", "Whether the user may choose several options. Defaults to false."),
    text("options_1", "2 to 4 options, one per line: \"Label: what choosing it means\"."),
    optionalText("question_2"),
    optionalText("header_2"),
    optionalChoice("multi_select_2"),
    optionalText("options_2"),
    optionalText("question_3"),
    optionalText("header_3"),
    optionalChoice("multi_select_3"),
    optionalText("options_3"),
    optionalText("question_4"),
    optionalText("header_4"),
    optionalChoice("multi_select_4"),
    optionalText("options_4"),
};

// readUserQuestions() reads the arguments, so that the session, which
// asks the questions, reads them the same way.
Result executeAskUserQuestion(const ToolArguments& arguments, const std::stop_token stop_token,
                              ToolConnection& /*connection*/) {
    TRY(questions, readUserQuestions(arguments));
    if (stop_token.stop_requested()) return std::unexpected("Tool execution interrupted");
    TRY(output, askUserQuestions(questions));
    return ToolResult{.output = std::move(output)};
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
    .parameters = schema<ask_user_question_parameters>,
    .execute = executeAskUserQuestion,
    .interactive_only = true,
};

}  // namespace builtin

}  // namespace microcodex

MICROCODEX_SIZE_END
