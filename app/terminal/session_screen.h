// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <csignal>
#include <expected>
#include <string>

#include "libmicrocodex/microcodex.h"

namespace microcodex {

// Run one interactive terminal session. The function owns the terminal
// until the user quits and restores it before returning. `config` must stay.
// Returns once the user quits or a signal handler sets `end_requested`.
std::expected<void, std::string> runInteractive(const microcodex_config* config,
                                                const volatile std::sig_atomic_t& end_requested);

}  // namespace microcodex
