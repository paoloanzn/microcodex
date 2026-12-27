// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#include "libmicrocodex/tools/declaration.h"

#include <cstddef>
#include <expected>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "libmicrocodex/error_return.h"
#include "libmicrocodex/join_and_trim.h"
#include "libmicrocodex/json.h"
#include "libmicrocodex/size_optimization.h"
#include "libmicrocodex/tools/argument_schema.h"

MICROCODEX_SIZE_BEGIN

namespace microcodex {

namespace {

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): a member and its value.
std::expected<bool, std::string> parseBoolean(const std::string_view name, const std::string_view value) {
    if (value == "true") return true;
    if (value == "false") return false;
    return std::unexpected(concat({"JSON member '", name, "' is not a boolean"}));
}

}  // namespace

std::expected<std::string, std::string> ToolArguments::string(const std::string_view name) const {
    TRY(value, json::scalarMember(json_, name));
    return json::string(value);
}

std::expected<std::string, std::string> ToolArguments::optionalString(const std::string_view name) const {
    TRY(value, json::findJsonMember(json_, name));
    if (!value) return std::string();
    return json::string(*value);
}

std::expected<std::size_t, std::string> ToolArguments::size(const std::string_view name) const {
    TRY(value, json::scalarMember(json_, name));
    if (auto result = json::unsignedInteger<std::size_t>(value)) return *result;
    return std::unexpected(concat({"JSON member '", name, "' is not a non-negative integer"}));
}

std::expected<bool, std::string> ToolArguments::boolean(const std::string_view name) const {
    TRY(value, json::scalarMember(json_, name));
    return parseBoolean(name, value);
}

std::expected<bool, std::string> ToolArguments::boolean(const std::string_view name, const bool default_value) const {
    TRY(value, json::findJsonMember(json_, name));
    if (!value) return default_value;
    return parseBoolean(name, *value);
}

}  // namespace microcodex

namespace microcodex::detail {

std::string toolJsonString(const ToolJsonFields& fields) {
    return json::object(R"({"type":"function","name":$,"description":$,"strict":false,"parameters":$})", fields.name,
                        fields.description, json::Raw{fields.parameters});
}

}  // namespace microcodex::detail

namespace microcodex::builtin::detail {

std::expected<std::vector<Argument>, std::string> readArguments(const ToolArguments& call,
                                                                const std::string_view schema,
                                                                const std::span<const Field> fields,
                                                                const std::stop_token& stop_token) {
    std::vector<Argument> arguments(fields.size());
    for (std::size_t index = 0; index < fields.size(); ++index) {
        const Field& field = fields[index];
        const std::string_view name = schema.substr(field.name_start, field.name_length);
        if (field.type == Parameter::Type::Text) {
            TRY(text, field.required ? call.string(name) : call.optionalString(name));
            arguments[index].text = std::move(text);
        } else if (field.type == Parameter::Type::Count) {
            TRY(number, call.size(name));
            arguments[index].number = number;
        } else {
            TRY(flag, field.required ? call.boolean(name) : call.boolean(name, false));
            arguments[index].number = flag ? 1 : 0;
        }
    }
    if (stop_token.stop_requested()) return std::unexpected("Tool execution interrupted");
    return arguments;
}

Result toResult(std::expected<std::string, std::string> output) {
    TRY(text, std::move(output));
    return ToolResult{.output = std::move(text)};
}

}  // namespace microcodex::builtin::detail

MICROCODEX_SIZE_END
