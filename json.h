// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <charconv>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <initializer_list>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>
#include <vector>

// Reads and writes JSON without building a value tree. Documents stay text:
// a lookup returns a view of the original bytes, so an item received from the
// API can be stored and sent back unchanged.
namespace microcodex::json {

// --- Scanning ----------------------------------------------------------------

using JsonMember = std::expected<std::optional<std::string_view>, std::string>;

std::expected<void, std::string> skipJsonValue(std::string_view json, std::size_t& position, std::size_t depth = 0);
JsonMember findJsonMember(std::string_view object, std::string_view key);
std::expected<std::optional<std::string>, std::string> jsonStringMember(std::string_view object, std::string_view key);
std::expected<std::string, std::string> requiredJsonString(std::string_view object, std::string_view key);
std::expected<std::vector<std::string_view>, std::string> jsonArrayElements(std::string_view array);
std::expected<std::string_view, std::string> scalarMember(std::string_view object, std::string_view name);
std::expected<std::string, std::string> string(std::string_view value);
// Validate one object and write it on one line with the usual string escaping.
std::expected<std::string, std::string> compactObject(std::string_view value);

// Follows member names down through nested objects. Nothing when a level is
// missing or cannot be parsed, for callers that then use a fallback.
std::optional<std::string_view> valueAt(std::string_view object, std::initializer_list<std::string_view> path);
std::optional<std::string> stringAt(std::string_view object, std::initializer_list<std::string_view> path);

template <std::unsigned_integral Integer>
std::optional<Integer> unsignedInteger(const std::string_view value) {
    Integer result = 0;
    const char* end = std::to_address(value.end());
    const auto [parsed_end, error] = std::from_chars(std::to_address(value.begin()), end, result);
    if (error != std::errc{} || parsed_end != end) return std::nullopt;
    return result;
}

// --- Decoding ----------------------------------------------------------------

// Decodes the members of one object. The first error is kept and every read
// after it returns an empty value, so a caller reads all of its fields in order
// and checks once:
//
//     json::Reader record(line);
//     Point point{.x = record.number("x"), .label = record.string("label")};
//     return record.finish(std::move(point));
class Reader {
public:
    explicit Reader(const std::string_view object) : object_(object) {}

    // A member as the raw text of its value, required or not.
    std::string_view value(std::string_view name);
    std::optional<std::string_view> optionalValue(std::string_view name);
    // A required string, unsigned integer or array.
    std::string string(std::string_view name);
    std::uint64_t number(std::string_view name);
    std::vector<std::string_view> array(std::string_view name);
    // A string or unsigned integer that may be absent. A number may be null too.
    std::optional<std::string> optionalString(std::string_view name);
    std::optional<std::uint64_t> optionalNumber(std::string_view name);

    // Records an error of the caller's own, unless there already is one.
    void require(const bool valid, const std::string_view message) {
        if (!valid) fail({message});
    }

    [[nodiscard]] bool failed() const { return failed_; }
    // The first error, to return from a function whose result is expected.
    [[nodiscard]] std::unexpected<std::string> error() { return std::unexpected(std::move(error_)); }
    // The decoded value, or the first error.
    template <typename Value>
    [[nodiscard]] std::expected<Value, std::string> finish(Value value) {
        if (failed_) return error();
        return value;
    }

private:
    // Unwraps a result, or keeps its error and returns an empty value.
    template <typename Value>
    Value take(std::expected<Value, std::string> result);
    void fail(std::initializer_list<std::string_view> message);

    std::string_view object_;
    std::string error_;
    bool failed_ = false;
};

// --- Writing -----------------------------------------------------------------

void appendJsonString(std::string& json, std::string_view value);
// Quote complete UTF-8 fragments as one string without first joining them.
void appendJsonString(std::string& json, std::span<const std::string_view> parts);

// Text that already is JSON and is written as it is.
struct Raw {
    std::string_view text;
};
// A string that is written as null when it is empty.
struct NullIfEmpty {
    std::string_view text;
};
// A string whose whole member is left out when it is empty. It must not be the
// first member of its object.
struct OmitIfEmpty {
    std::string_view text;
};

namespace detail {

// One placeholder's value with its type erased, so that all templates share
// one renderer.
struct Value {
    enum class Kind : std::uint8_t { Raw, Quoted, Signed, Unsigned, Omitted };
    std::string_view text;
    std::uint64_t number = 0;
    Kind kind = Kind::Raw;
};

constexpr Value erase(const std::string_view text) { return {.text = text, .kind = Value::Kind::Quoted}; }
// A string that may be absent is written as null then.
template <std::same_as<std::optional<std::string>> Text>
constexpr Value erase(const Text& text) {
    return text ? erase(std::string_view(*text)) : Value{.text = "null"};
}
constexpr Value erase(const Raw raw) { return {.text = raw.text}; }
constexpr Value erase(const NullIfEmpty value) {
    return value.text.empty() ? Value{.text = "null"} : erase(value.text);
}
constexpr Value erase(const OmitIfEmpty value) {
    return value.text.empty() ? Value{.text = {}, .kind = Value::Kind::Omitted} : erase(value.text);
}
template <std::integral Integer>
constexpr Value erase(const Integer number) {
    if constexpr (std::same_as<Integer, bool>) {
        return {.text = number ? "true" : "false"};
    } else {
        return {.text = {},
                .number = static_cast<std::uint64_t>(number),
                .kind = std::signed_integral<Integer> ? Value::Kind::Signed : Value::Kind::Unsigned};
    }
}

void render(std::string& json, std::string_view text, std::initializer_list<Value> values);

// Parses a template during compilation. Reaching a throw makes the call that
// uses the template ill-formed, so a typo in it is a compile error.
class TemplateChecker {
public:
    consteval explicit TemplateChecker(const std::string_view text) : rest_(text) {}

    // One complete JSON value.
    consteval void whole() {
        value();
        if (!rest_.empty()) throw "text after the JSON value";
    }
    // Any piece of a document: only its strings have to be complete.
    consteval void piece() {
        while (!rest_.empty()) {
            if (rest_.front() == '"') {
                string();
            } else {
                if (rest_.front() == '$') ++placeholders_;
                rest_.remove_prefix(1);
            }
        }
    }
    [[nodiscard]] consteval std::size_t placeholders() const { return placeholders_; }

private:
    consteval bool take(const char character) {
        if (!rest_.starts_with(character)) return false;
        rest_.remove_prefix(1);
        return true;
    }
    consteval void expect(const char character) {
        if (!take(character)) throw "unexpected character in the JSON template";
    }
    consteval void string() {
        expect('"');
        while (!take('"')) {
            if (rest_.empty() || rest_.front() == '\\' || rest_.front() == '$')
                throw "unsupported string in the JSON template";
            rest_.remove_prefix(1);
        }
    }
    consteval void value() {
        if (take('$')) {
            ++placeholders_;
        } else if (take('{')) {
            if (take('}')) return;
            for (bool more = true; more; more = take(',')) {
                string();
                expect(':');
                value();
            }
            expect('}');
        } else if (take('[')) {
            if (take(']')) return;
            for (bool more = true; more; more = take(',')) value();
            expect(']');
        } else if (rest_.starts_with('"')) {
            string();
        } else {
            literal();
        }
    }

    consteval void literal() {
        for (const std::string_view literal : {"true", "false", "null"}) {
            if (!rest_.starts_with(literal)) continue;
            rest_.remove_prefix(literal.size());
            return;
        }
        throw "unsupported value in the JSON template";
    }

    std::string_view rest_;
    std::size_t placeholders_ = 0;
};

template <bool Whole, typename... Values>
class Template {
public:
    // NOLINTNEXTLINE(google-explicit-constructor): a literal argument converts to its checked template.
    consteval Template(const char* text) : text_(text) {
        TemplateChecker checker(text_);
        if (Whole) {
            checker.whole();
        } else {
            checker.piece();
        }
        if (checker.placeholders() != sizeof...(Values)) throw "one value is needed for each placeholder";
    }
    [[nodiscard]] constexpr std::string_view text() const { return text_; }

private:
    std::string_view text_;
};

}  // namespace detail

// Fills a JSON document in: each $ in `text` stands for the next value, which
// is quoted and escaped when it is a string. The template is checked at compile
// time to be valid JSON with one placeholder per value:
//
//     json::object(R"({"type":"function_call_output","call_id":$,"output":$})", id, output)
template <typename... Values>
[[nodiscard]] std::string object(const detail::Template<true, std::type_identity_t<Values>...> text,
                                 const Values&... values) {
    std::string json;
    detail::render(json, text.text(), {detail::erase(values)...});
    return json;
}

// The same for a piece of a document that is put together in steps.
template <typename... Values>
void append(std::string& json, const detail::Template<false, std::type_identity_t<Values>...> text,
            const Values&... values) {
    detail::render(json, text.text(), {detail::erase(values)...});
}

}  // namespace microcodex::json
