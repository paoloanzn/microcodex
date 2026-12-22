// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <expected>
#include <string>

namespace microcodex {

std::expected<void, std::string> write(const std::string& path, std::string_view content);

}  // namespace microcodex
