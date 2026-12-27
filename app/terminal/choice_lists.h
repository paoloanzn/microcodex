// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstddef>
#include <span>
#include <string>
#include <vector>

#include "app/terminal/path_mentions.h"
#include "app/terminal/styled_text.h"
#include "libmicrocodex/sessions/slash_commands.h"
#include "libmicrocodex/tools/ask_user_question.h"

namespace microcodex {

// The ask_user_question panel. It walks through the questions one at a time;
// row options.size() is the "Other" row, which takes typed text.
struct OpenQuestions {
    std::vector<UserQuestion> questions;
    std::vector<std::string> answers;
    std::vector<bool> checked;
    std::string other;
    std::size_t selected = 0;

    [[nodiscard]] const UserQuestion& current() const { return questions[answers.size()]; }
    [[nodiscard]] bool onOther() const { return selected == current().options.size(); }
};

// A picker with its title and options.
std::vector<ui::StyledLine> pickerLines(const OpenPicker& picker, int width);
// The menu of the slash commands that match what the user typed.
std::vector<ui::StyledLine> commandLines(std::span<const SlashCommand* const> commands, std::size_t selected,
                                         int width);
// The list of paths for the `@` mention being typed.
std::vector<ui::StyledLine> mentionLines(const PathMentions& mentions, int width);
// The question being answered, its options and the "Other" row.
std::vector<ui::StyledLine> questionLines(const OpenQuestions& open, int width);

// Moves a list's selection on Up and Down, and around at the ends. Returns
// false for any other key.
bool moveSelection(std::size_t& selected, std::size_t count, const tb_event& event);

}  // namespace microcodex
