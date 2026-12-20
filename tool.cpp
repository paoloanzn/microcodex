// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#include "tool.h"

#include <cstddef>
#include <expected>
#include <optional>
#include <string>
#include <string_view>

#include "concat.h"
#include "json.h"
#include "size-policy.h"

MICROCODEX_SIZE_BEGIN

namespace microcodex {

std::expected<std::string, std::string> ToolArguments::string(const std::string_view name) const {
    auto value = json::scalarMember(json_, name);
    if (!value) return std::unexpected(value.error());
    return json::string(*value);
}

std::expected<std::string, std::string> ToolArguments::optionalString(const std::string_view name) const {
    auto value = json::findJsonMember(json_, name);
    if (!value) return std::unexpected(value.error());
    const std::optional<std::string_view>& member = *value;
    if (!member) return std::string();
    return json::string(*member);
}

std::expected<std::size_t, std::string> ToolArguments::size(const std::string_view name) const {
    auto value = json::scalarMember(json_, name);
    if (!value) return std::unexpected(value.error());
    auto result = json::unsignedInteger<std::size_t>(*value);
    if (!result) return std::unexpected(concat({"JSON member '", name, "' is not a non-negative integer"}));
    return *result;
}

std::expected<bool, std::string> ToolArguments::boolean(const std::string_view name) const {
    auto value = json::scalarMember(json_, name);
    if (!value) return std::unexpected(value.error());
    if (*value == "true") return true;
    if (*value == "false") return false;
    return std::unexpected(concat({"JSON member '", name, "' is not a boolean"}));
}

std::expected<bool, std::string> ToolArguments::boolean(const std::string_view name, const bool default_value) const {
    auto value = json::findJsonMember(json_, name);
    if (!value) return std::unexpected(value.error());
    const std::optional<std::string_view>& member = *value;
    if (!member) return default_value;
    if (*member == "true") return true;
    if (*member == "false") return false;
    return std::unexpected(concat({"JSON member '", name, "' is not a boolean"}));
}

}  // namespace microcodex

namespace microcodex::detail {

std::string toolJsonString(const ToolJsonFields& fields) {
    std::string json = R"({"type":"function","name":)";
    microcodex::json::appendString(json, fields.name);
    json += R"(,"description":)";
    microcodex::json::appendString(json, fields.description);
    json += R"(,"strict":false,"parameters":)";
    json += fields.parameters;
    json += '}';
    return json;
}

}  // namespace microcodex::detail

MICROCODEX_SIZE_END
