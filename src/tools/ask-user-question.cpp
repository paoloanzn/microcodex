// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#include "tools/ask-user-question.h"

#include <cstddef>
#include <expected>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "tools/tool.h"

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
            return std::unexpected("Give question " + std::to_string(index + 1) +
                                   " 2 to 4 options, one per line in its options member");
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

}  // namespace microcodex
