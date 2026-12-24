// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <string>
#include <string_view>

#include "model-catalog.h"

namespace microcodex {

// Assemble the shared prompt, provider guidance and session context in one allocation.
std::string codingAgentSystemPrompt(Provider provider, std::string_view skills, bool interactive);

}  // namespace microcodex
