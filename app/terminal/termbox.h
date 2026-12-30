// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <termbox2.h>

namespace microcodex::terminal {

constexpr unsigned char paste_start_event = 4;
constexpr unsigned char paste_end_event = 5;

int enableBracketedPaste();
void disableBracketedPaste();

// tb_peek_event, but an Escape byte that ends a read waits briefly for the
// rest of its sequence, and a partly read sequence or character is no event yet.
int peekEvent(tb_event* event, int timeout_ms);

}  // namespace microcodex::terminal
