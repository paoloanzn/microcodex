// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <array>
#include <string_view>

#include "model-catalog.h"

namespace microcodex {

// Borrow the static instructions and the agent's skill catalog so the wire
// encoders can quote them directly into the request as a single string.
using SystemPrompt = std::array<std::string_view, 12>;
SystemPrompt codingAgentSystemPrompt(Provider provider, std::string_view skills, bool interactive);

}  // namespace microcodex
