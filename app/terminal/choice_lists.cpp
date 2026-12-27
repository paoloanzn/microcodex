// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#include "app/terminal/choice_lists.h"

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "app/terminal/path_mentions.h"
#include "app/terminal/styled_text.h"
#include "libmicrocodex/join_and_trim.h"
#include "libmicrocodex/sessions/slash_commands.h"
#include "libmicrocodex/size_optimization.h"
#include "libmicrocodex/tools/ask_user_question.h"

MICROCODEX_SIZE_BEGIN

namespace microcodex {

namespace {

using ui::appendLines;
using ui::appendSpan;
using ui::decodeCodepoint;
using ui::lineWithPrefix;
using ui::muted_foreground;
using ui::StyledLine;
using ui::StyledSpan;
using ui::textWidth;
using ui::wrapStyledSpans;

constexpr std::size_t maximum_overlay_rows = 10;
constexpr uintattr_t question_foreground = 117;

// Wraps `text` after `prefix`, lining continuation rows up under the text.
// When that leaves too few columns, continuation rows start near the left
// edge instead.
void appendWrappedAfter(std::vector<StyledLine>& lines, const StyledLine& prefix,
                        const std::span<const StyledSpan> text, const int width) {
    constexpr int minimum_text_columns = 20;
    constexpr int narrow_indent = 4;
    int indent = 0;
    for (const StyledSpan& span : prefix.spans) {
        indent += textWidth(span.text);
    }
    if (width - indent < minimum_text_columns) indent = std::min(indent, narrow_indent);
    appendLines(lines, wrapStyledSpans(text, width, prefix,
                                       lineWithPrefix({{.text = std::string(static_cast<std::size_t>(indent), ' ')}})));
}

uintattr_t choiceForeground(const bool selected) { return selected ? TB_DEFAULT | TB_BOLD : TB_DEFAULT; }

// The start of a row the user can choose.
StyledLine choicePrefix(const std::string_view label, const bool selected) {
    StyledLine prefix;
    appendSpan(prefix, selected ? "› " : "  ", selected ? TB_DEFAULT | TB_BOLD : muted_foreground);
    appendSpan(prefix, label, choiceForeground(selected));
    return prefix;
}

// The first row shown of a list, so that the selected one is in view.
std::size_t firstShown(const std::size_t count, const std::size_t selected) {
    const std::size_t rows = std::min(count, maximum_overlay_rows);
    return std::min(selected >= rows ? selected - rows + 1 : 0, count - rows);
}

// One row of a picker, a question or the command menu.
struct Choice {
    std::string label;
    std::string_view description;
};

// Adds the choices with their descriptions lined up. Of a long list it shows
// a window that has the selected row in it.
void appendChoices(std::vector<StyledLine>& lines, const std::span<const Choice> choices, const std::size_t selected,
                   const int width) {
    std::size_t label_width = 0;
    for (const Choice& choice : choices) label_width = std::max(label_width, choice.label.size());
    const std::size_t rows = std::min(choices.size(), maximum_overlay_rows);
    const std::size_t start = firstShown(choices.size(), selected);
    for (std::size_t index = start; index < start + rows; ++index) {
        std::string label = choices[index].label;
        label.resize(label_width + 3, ' ');
        const StyledSpan description{.text = std::string(choices[index].description), .foreground = muted_foreground};
        appendWrappedAfter(lines, choicePrefix(label, index == selected), {&description, 1}, width);
    }
}

}  // namespace

std::vector<StyledLine> pickerLines(const OpenPicker& picker, const int width) {
    std::vector<StyledLine> lines;
    const StyledSpan title{.text = picker.title, .foreground = TB_DEFAULT | TB_BOLD};
    appendWrappedAfter(lines, lineWithPrefix({{.text = "  "}}), {&title, 1}, width);
    std::vector<Choice> choices;
    choices.reserve(picker.options.size());
    for (const PickerOption& option : picker.options) {
        choices.push_back({.label = option.label, .description = option.description});
    }
    appendChoices(lines, choices, picker.selected, width);
    return lines;
}

std::vector<StyledLine> commandLines(const std::span<const SlashCommand* const> commands, const std::size_t selected,
                                     const int width) {
    std::vector<Choice> choices;
    choices.reserve(commands.size());
    for (const SlashCommand* command : commands) {
        const std::string_view hint = command->hint;
        choices.push_back({.label = concat({"/", command->name, hint.empty() ? "" : " ", hint}),
                           .description = command->description});
    }
    std::vector<StyledLine> lines;
    appendChoices(lines, choices, selected, width);
    return lines;
}

std::vector<StyledLine> mentionLines(const PathMentions& mentions, const int width) {
    const std::vector<std::string>& paths = mentions.matches();
    std::vector<StyledLine> lines;
    const std::size_t rows = std::min(paths.size(), maximum_overlay_rows);
    const std::size_t start = firstShown(paths.size(), mentions.selected());
    for (std::size_t index = start; index < start + rows; ++index) {
        // The end of a path says more than its start.
        std::string_view path = paths[index];
        const int columns = std::max(width - 4, 1);
        const bool shortened = textWidth(path) > columns;
        while (textWidth(path) > columns) path.remove_prefix(decodeCodepoint(path, 0).second);
        lines.push_back(choicePrefix(concat({shortened ? "…" : "", path}), index == mentions.selected()));
    }
    return lines;
}

std::vector<StyledLine> questionLines(const OpenQuestions& open, const int width) {
    std::vector<StyledLine> lines;
    const UserQuestion& question = open.current();
    StyledLine prefix;
    if (!question.header.empty()) {
        appendSpan(prefix, concat({"  [", question.header, "]"}), question_foreground | TB_BOLD);
    }
    appendSpan(prefix, "  ");
    StyledLine text;
    appendSpan(text, question.question, TB_DEFAULT | TB_BOLD);
    if (open.questions.size() > 1) {
        appendSpan(
            text,
            concat({"  (", std::to_string(open.answers.size() + 1), "/", std::to_string(open.questions.size()), ")"}),
            muted_foreground);
    }
    appendWrappedAfter(lines, prefix, text.spans, width);

    std::vector<Choice> choices;
    choices.reserve(question.options.size());
    for (const QuestionOption& option : question.options) {
        const std::size_t index = choices.size();
        const std::string_view box = open.checked[index] ? "[x] " : "[ ] ";
        choices.push_back(
            {.label = concat({std::to_string(index + 1), ". ", question.multi_select ? box : "", option.label}),
             .description = option.description});
    }
    appendChoices(lines, choices, open.selected, width);

    const bool empty = open.other.empty();
    const StyledSpan answer{.text = empty ? "type your own answer" : open.other + (open.onOther() ? "▏" : ""),
                            .foreground = static_cast<uintattr_t>(empty ? muted_foreground | TB_DIM : TB_DEFAULT)};
    appendWrappedAfter(lines, choicePrefix(std::to_string(choices.size() + 1) + ". Other: ", open.onOther()),
                       {&answer, 1}, width);
    return lines;
}

bool moveSelection(std::size_t& selected, const std::size_t count, const tb_event& event) {
    if (event.key == TB_KEY_ARROW_UP) {
        selected = (selected == 0 ? count : selected) - 1;
        return true;
    }
    if (event.key == TB_KEY_ARROW_DOWN) {
        selected = (selected + 1) % count;
        return true;
    }
    return false;
}

}  // namespace microcodex

MICROCODEX_SIZE_END
