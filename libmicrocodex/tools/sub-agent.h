// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#pragma once

namespace microcodex {

// Whether the agent tool of another MicroCodex started this process. Such a
// process gets no ToolConnection::sub_agent_program, so sub-agents never nest.
bool isSubAgent();

}  // namespace microcodex
