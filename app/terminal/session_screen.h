// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <csignal>
#include <expected>
#include <string>

#include "libmicrocodex/sessions/slash_commands.h"
#include "libmicrocodex/turns/codex_api.h"

namespace microcodex {

// Run one interactive terminal session. The function owns the terminal
// until the user quits and restores it before returning. `commands` are the
// slash commands the composer offers.
// Returns once the user quits or a signal handler sets `end_requested`.
std::expected<void, std::string> runInteractive(CodexApiConfig config, const SlashCommandRegistry& commands,
                                                const volatile std::sig_atomic_t& end_requested);

}  // namespace microcodex
