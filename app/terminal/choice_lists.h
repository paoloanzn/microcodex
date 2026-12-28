// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstddef>
#include <span>
#include <string>
#include <vector>

#include "app/terminal/styled_text.h"
#include "libmicrocodex/microcodex.h"

namespace microcodex {

// Copies of what an event of the session holds, which is gone once it is handled.
struct Choice {
    std::string label;
    std::string description;
    // Of a picker: the slash command that choosing it runs.
    std::string command;
};

struct Picker {
    std::string title;
    std::vector<Choice> choices;
    std::size_t selected = 0;
};

struct Question {
    std::string text;
    std::string header;
    std::vector<Choice> choices;
    bool multi_select = false;
};

std::vector<Choice> copyChoices(std::span<const microcodex_option> options);

// The ask_user_question panel. It walks through the questions one at a time;
// row choices.size() is the "Other" row, which takes typed text.
struct OpenQuestions {
    std::vector<Question> questions;
    std::vector<std::string> answers;
    std::vector<bool> checked;
    std::string other;
    std::size_t selected = 0;

    [[nodiscard]] const Question& current() const { return questions[answers.size()]; }
    [[nodiscard]] bool onOther() const { return selected == current().choices.size(); }
};

// A picker with its title and options.
std::vector<ui::StyledLine> pickerLines(const Picker& picker, int width);
// The menu of the slash commands that match what the user typed.
std::vector<ui::StyledLine> commandLines(std::span<const microcodex_command> commands, std::size_t selected, int width);
// The menu of the skills that match what the user typed.
Picker skillPicker(std::span<const microcodex_skill> skills, int width);
// The question being answered, its options and the "Other" row.
std::vector<ui::StyledLine> questionLines(const OpenQuestions& open, int width);

// Moves a list's selection on Up and Down, and around at the ends. Returns
// false for any other key.
bool moveSelection(std::size_t& selected, std::size_t count, const tb_event& event);

}  // namespace microcodex
