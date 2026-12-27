// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <algorithm>
#include <array>
#include <chrono>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

#include "libmicrocodex/error_return.h"
#include "libmicrocodex/size_optimization.h"
#include "libmicrocodex/tools/declaration.h"
#include "libmicrocodex/tools/registration.h"

MICROCODEX_SIZE_BEGIN

namespace microcodex {

struct ToolConnection;

}  // namespace microcodex

namespace microcodex::builtin {

using Result = std::expected<ToolResult, std::string>;
struct Definition {
    std::string_view description;
    std::string_view parameters;
    Result (&execute)(const ToolArguments&, std::stop_token, ToolConnection&);
    // Left out without a ToolConnection::sub_agent_program.
    bool starts_sub_agents = false;
    bool interactive_only = false;
    std::optional<std::chrono::seconds> timeout = std::nullopt;
};

// One member of a tool's arguments. A tool lists its parameters once:
// schema<> makes the JSON Schema the model sees from the list, and execute<>
// the code that reads the arguments. Both are made at compile time.
struct Parameter {
    enum class Type : std::uint8_t {
        Text,   // std::string
        Count,  // std::size_t
        Flag,   // bool
    };
    std::string_view name;
    Type type = Type::Text;
    std::string_view description;
    // An optional parameter that is left out reads as an empty string or false.
    bool required = true;
    // Whether the schema says that a flag defaults to false.
    bool show_default = false;
};

constexpr Parameter text(const std::string_view name, const std::string_view description = {}) {
    return {.name = name, .description = description};
}
constexpr Parameter optionalText(const std::string_view name, const std::string_view description = {}) {
    return {.name = name, .description = description, .required = false};
}
constexpr Parameter count(const std::string_view name) { return {.name = name, .type = Parameter::Type::Count}; }
constexpr Parameter optionalFlag(const std::string_view name) {
    return {.name = name, .type = Parameter::Type::Flag, .required = false, .show_default = true};
}

namespace detail {

constexpr std::string buildSchema(const std::span<const Parameter> parameters) {
    std::string properties;
    std::string required;
    for (const Parameter& parameter : parameters) {
        const std::string name = '"' + std::string(parameter.name) + '"';
        if (!properties.empty()) properties += ',';
        properties += name;
        switch (parameter.type) {
            case Parameter::Type::Text: properties += R"(:{"type":"string")"; break;
            case Parameter::Type::Count: properties += R"(:{"type":"integer","minimum":0)"; break;
            case Parameter::Type::Flag: properties += R"(:{"type":"boolean")"; break;
        }
        if (parameter.show_default) properties += R"(,"default":false)";
        if (!parameter.description.empty()) {
            properties += R"(,"description":")";
            for (const char character : parameter.description) {
                if (character == '"' || character == '\\') properties += '\\';
                properties += character;
            }
            properties += '"';
        }
        properties += '}';
        if (parameter.required) {
            if (!required.empty()) required += ',';
            required += name;
        }
    }
    return R"({"type":"object","properties":{)" + properties + R"(},"required":[)" + required +
           R"(],"additionalProperties":false})";
}

template <const auto& Parameters>
inline constexpr auto schema_text = []() consteval {
    std::array<char, buildSchema(Parameters).size()> text{};
    std::ranges::copy(buildSchema(Parameters), text.begin());
    return text;
}();

template <const auto& Parameters>
inline constexpr std::string_view schema_view{schema_text<Parameters>.data(), schema_text<Parameters>.size()};

// What reading an argument needs. The name is a part of the schema's text, so
// that a list of fields holds no pointers.
struct Field {
    std::uint16_t name_start;
    std::uint8_t name_length;
    Parameter::Type type;
    bool required;
};

template <const auto& Parameters>
inline constexpr auto fields = []() consteval {
    std::array<Field, Parameters.size()> result{};
    std::ranges::transform(Parameters, result.begin(), [](const Parameter& parameter) {
        const std::string member = '"' + std::string(parameter.name) + "\":{";
        return Field{.name_start = static_cast<std::uint16_t>(schema_view<Parameters>.find(member) + 1),
                     .name_length = static_cast<std::uint8_t>(parameter.name.size()),
                     .type = parameter.type,
                     .required = parameter.required};
    });
    return result;
}();

// One argument of a call, for any type of parameter. A flag is a number too.
struct Argument {
    std::string text;
    std::size_t number = 0;

    template <typename Type>
    [[nodiscard]] Type as() {
        if constexpr (std::same_as<Type, std::string>) {
            return std::move(text);
        } else if constexpr (std::same_as<Type, bool>) {
            return number != 0;
        } else {
            return number;
        }
    }
};

// Reads the arguments in the order of the fields. The error is the first bad
// argument, or a stop request.
std::expected<std::vector<Argument>, std::string> readArguments(const ToolArguments& call, std::string_view schema,
                                                                std::span<const Field> fields,
                                                                const std::stop_token& stop_token);

// A tool that returns text gives the model that text.
inline Result toResult(Result result) { return result; }
Result toResult(std::expected<std::string, std::string> output);

// The type that owns the argument for a function's parameter.
template <typename Type>
using Owned = std::conditional_t<std::same_as<std::remove_cvref_t<Type>, std::string_view>, std::string,
                                 std::remove_cvref_t<Type>>;

template <typename Type>
consteval bool holds(const Parameter::Type type) {
    switch (type) {
        case Parameter::Type::Text: return std::same_as<Owned<Type>, std::string>;
        case Parameter::Type::Count: return std::same_as<Owned<Type>, std::size_t>;
        case Parameter::Type::Flag: return std::same_as<Owned<Type>, bool>;
    }
    return false;
}

// Calls a tool's function with its arguments. The function's own signature
// says which types it takes; it must agree with the list of parameters.
template <auto& Function, const auto& Parameters>
struct Call {
    template <typename Value, typename... Types>
    static Result run(std::expected<Value, std::string> (& /*Function*/)(Types...), const ToolArguments& call,
                      const std::stop_token& stop_token, [[maybe_unused]] ToolConnection& connection) {
        constexpr std::size_t count = Parameters.size();
        TRY(arguments, readArguments(call, schema_view<Parameters>, fields<Parameters>, stop_token));
        return [&]<std::size_t... Index>(std::index_sequence<Index...>) {
            constexpr bool stoppable = sizeof...(Types) > count;
            constexpr bool connected = sizeof...(Types) > count + 1;
            using Signature = std::tuple<Types...>;
            static_assert(sizeof...(Types) == count + (stoppable ? 1 : 0) + (connected ? 1 : 0) &&
                              (holds<std::tuple_element_t<Index, Signature>>(Parameters[Index].type) && ...),
                          "The tool's function does not match its parameters");
            if constexpr (connected) {
                return toResult(
                    Function(arguments[Index].template as<Owned<std::tuple_element_t<Index, Signature>>>()...,
                             stop_token, connection));
            } else if constexpr (stoppable) {
                return toResult(Function(
                    arguments[Index].template as<Owned<std::tuple_element_t<Index, Signature>>>()..., stop_token));
            } else {
                return toResult(
                    Function(arguments[Index].template as<Owned<std::tuple_element_t<Index, Signature>>>()...));
            }
        }(std::make_index_sequence<count>{});
    }
};

}  // namespace detail

// The JSON Schema of a parameter list, as text in the executable's constants.
template <const auto& Parameters>
inline constexpr std::string_view schema = detail::schema_view<Parameters>;

// Runs `Function` with the arguments of a call. It takes one argument for each
// parameter, then a std::stop_token if it can run for long, then the
// ToolConnection if it also needs its agent, and returns the output for the
// model or a whole ToolResult.
template <auto& Function, const auto& Parameters>
Result execute(const ToolArguments& arguments, const std::stop_token stop_token, ToolConnection& connection) {
    return detail::Call<Function, Parameters>::run(Function, arguments, stop_token, connection);
}

extern const Definition read_tool;
extern const Definition write_tool;
extern const Definition edit_tool;
extern const Definition glob_tool;
extern const Definition bash_tool;
extern const Definition agent_tool;
extern const Definition ask_user_question_tool;

}  // namespace microcodex::builtin

MICROCODEX_SIZE_END
