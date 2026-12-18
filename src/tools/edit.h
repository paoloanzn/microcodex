// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <expected>
#include <string>
#include <string_view>

#include "tools/tool.h"

namespace microcodex {

std::expected<EditResult, std::string> edit(const std::string& path, std::string_view old_content,
                                            std::string_view new_content, bool replace_all);

}  // namespace microcodex
