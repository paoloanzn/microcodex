// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "libmicrocodex/sessions/slash-command.h"
#include "libmicrocodex/turns/api.h"

namespace microcodex {

// Serves one interactive session to another program as JSON lines: commands on
// stdin, events on stdout. Returns the exit status once stdin is closed.
int runServe(CodexApiConfig config, const SlashCommandRegistry& commands);

}  // namespace microcodex
