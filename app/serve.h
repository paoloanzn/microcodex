// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <csignal>

#include "libmicrocodex/sessions/slash_commands.h"
#include "libmicrocodex/turns/codex_api.h"

namespace microcodex {

// Serves one interactive session to another program as JSON lines: commands on
// stdin, events on stdout. Returns the exit status once stdin is closed.
// Returns once the user quits or a signal handler sets `end_requested`.
int runServe(CodexApiConfig config, const SlashCommandRegistry& commands,
             const volatile std::sig_atomic_t& end_requested);

}  // namespace microcodex
