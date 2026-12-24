// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#include "json.h"

#include <bit>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <initializer_list>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "concat.h"
#include "size-policy.h"

MICROCODEX_SIZE_BEGIN

namespace microcodex::json {

namespace {

// Advance past JSON whitespace so callers can examine the next token.
// Example: for "  true", starting at 0 leaves position at the 't'.
void skipWhitespace(const std::string_view json, std::size_t& position) {
    while (position < json.size() && isSpace(json[position])) {
        ++position;
    }
}

// Advance past `token` if it comes next.
bool take(const std::string_view json, std::size_t& position, const char token) {
    if (position == json.size() || json[position] != token) return false;
    ++position;
    return true;
}

std::expected<std::uint32_t, std::string> parseHexCodePoint(const std::string_view json, std::size_t& position) {
    if (json.size() - position < 4) {
        return std::unexpected("Incomplete Unicode escape in JSON string");
    }

    std::uint32_t code_point = 0;
    for (std::size_t index = 0; index < 4; ++index) {
        const int digit = hexDigit(json[position++]);
        if (digit < 0) {
            return std::unexpected("Invalid Unicode escape in JSON string");
        }
        code_point = code_point * 16 + static_cast<std::uint32_t>(digit);
    }

    return code_point;
}

// Encode one decoded \uXXXX value as UTF-8. Surrogate pairs are combined by
// parseJsonString before reaching this routine.
void appendUtf8(std::string& output, const std::uint32_t code_point) {
    if (code_point <= 0x7f) {
        output += static_cast<char>(code_point);
    } else if (code_point <= 0x7ff) {
        output += static_cast<char>(0xc0 | (code_point >> 6));
        output += static_cast<char>(0x80 | (code_point & 0x3f));
    } else if (code_point <= 0xffff) {
        output += static_cast<char>(0xe0 | (code_point >> 12));
        output += static_cast<char>(0x80 | ((code_point >> 6) & 0x3f));
        output += static_cast<char>(0x80 | (code_point & 0x3f));
    } else {
        output += static_cast<char>(0xf0 | (code_point >> 18));
        output += static_cast<char>(0x80 | ((code_point >> 12) & 0x3f));
        output += static_cast<char>(0x80 | ((code_point >> 6) & 0x3f));
        output += static_cast<char>(0x80 | (code_point & 0x3f));
    }
}

// Decode the \uXXXX escape whose "\u" was just consumed, combining a surrogate
// pair into one code point, and append it to result as UTF-8.
std::expected<void, std::string> appendUnicodeEscape(const std::string_view json, std::size_t& position,
                                                     std::string& result) {
    auto first = parseHexCodePoint(json, position);
    if (!first) {
        return std::unexpected(first.error());
    }

    std::uint32_t code_point = *first;
    if (code_point >= 0xd800 && code_point <= 0xdbff) {
        if (json.size() - position < 6 || json[position] != '\\' || json[position + 1] != 'u') {
            return std::unexpected("Missing low surrogate in JSON string");
        }
        position += 2;
        auto second = parseHexCodePoint(json, position);
        if (!second || *second < 0xdc00 || *second > 0xdfff) {
            return std::unexpected("Invalid low surrogate in JSON string");
        }
        code_point = 0x10000 + ((code_point - 0xd800) << 10) + (*second - 0xdc00);
    } else if (code_point >= 0xdc00 && code_point <= 0xdfff) {
        return std::unexpected("Unexpected low surrogate in JSON string");
    }

    appendUtf8(result, code_point);
    return {};
}

// Append the character an escape sequence stands for. escaped is the byte after
// the backslash; position points just past it.
std::expected<void, std::string> appendEscape(const char escaped, const std::string_view json, std::size_t& position,
                                              std::string& result) {
    switch (escaped) {
        case '"': result += '"'; return {};
        case '\\': result += '\\'; return {};
        case '/': result += '/'; return {};
        case 'b': result += '\b'; return {};
        case 'f': result += '\f'; return {};
        case 'n': result += '\n'; return {};
        case 'r': result += '\r'; return {};
        case 't': result += '\t'; return {};
        case 'u': return appendUnicodeEscape(json, position, result);
        default: return std::unexpected("Invalid escape in JSON string");
    }
}

// Parse one quoted JSON string, unescaping characters and Unicode escapes.
// Example: parsing "\"line\\n\"" returns a string containing line + '\n'.
// On success position points immediately after the closing quote.
std::expected<std::string, std::string> parseJsonString(const std::string_view json, std::size_t& position) {
    if (position == json.size() || json[position] != '"') {
        return std::unexpected("Expected a JSON string");
    }

    ++position;
    std::string result;

    while (position < json.size()) {
        const auto character = static_cast<unsigned char>(json[position++]);

        if (character == '"') {
            return result;
        }
        if (character < 0x20) {
            return std::unexpected("Control character in JSON string");
        }
        if (character != '\\') {
            result += static_cast<char>(character);
            continue;
        }
        if (position == json.size()) {
            return std::unexpected("Incomplete escape in JSON string");
        }

        const char escaped = json[position++];
        auto appended = appendEscape(escaped, json, position, result);
        if (!appended) {
            return std::unexpected(std::move(appended.error()));
        }
    }

    return std::unexpected("Unterminated JSON string");
}

// Advance past a run of decimal digits.
void skipDigits(const std::string_view json, std::size_t& position) {
    while (position < json.size() && (std::isdigit(static_cast<unsigned char>(json[position])) != 0)) {
        ++position;
    }
}

// A member to look for while walking an object.
struct Wanted {
    std::string_view key;
    std::optional<std::string_view> value;
};

// Walk the members of an object whose '{' was just consumed. With `wanted`, stop
// at the member with its key; the rest of the object is not checked then.
// `depth` is the nesting depth of the values.
std::expected<void, std::string> walkObject(const std::string_view json, std::size_t& position, const std::size_t depth,
                                            Wanted* wanted = nullptr) {
    skipWhitespace(json, position);
    if (take(json, position, '}')) return {};

    while (position < json.size()) {
        auto key = parseJsonString(json, position);
        if (!key) return std::unexpected(std::move(key.error()));
        skipWhitespace(json, position);
        if (!take(json, position, ':')) return std::unexpected("Expected ':' in JSON object");
        skipWhitespace(json, position);

        const std::size_t start = position;
        auto value = skipJsonValue(json, position, depth);
        if (!value) return value;
        if (wanted != nullptr && *key == wanted->key) {
            wanted->value = json.substr(start, position - start);
            return {};
        }

        skipWhitespace(json, position);
        if (position == json.size()) break;
        if (take(json, position, '}')) return {};
        if (!take(json, position, ',')) return std::unexpected("Expected ',' in JSON object");
        skipWhitespace(json, position);
    }
    return std::unexpected("Unterminated JSON object");
}

// Walk the elements of an array whose '[' was just consumed, adding a view of
// each to `elements` when it is given.
std::expected<void, std::string> walkArray(const std::string_view json, std::size_t& position, const std::size_t depth,
                                           std::vector<std::string_view>* elements = nullptr) {
    skipWhitespace(json, position);
    if (take(json, position, ']')) return {};

    while (position < json.size()) {
        skipWhitespace(json, position);
        const std::size_t start = position;
        auto value = skipJsonValue(json, position, depth);
        if (!value) return value;
        if (elements != nullptr) elements->push_back(json.substr(start, position - start));

        skipWhitespace(json, position);
        if (position == json.size()) break;
        if (take(json, position, ']')) return {};
        if (!take(json, position, ',')) return std::unexpected("Expected ',' in JSON array");
    }
    return std::unexpected("Unterminated JSON array");
}

// Skip a JSON number: an optional minus, an integer part without leading zeros,
// then an optional fraction and exponent.
std::expected<void, std::string> skipJsonNumber(const std::string_view json, std::size_t& position) {
    const std::size_t start = position;
    if (json[position] == '-') {
        ++position;
    }
    if (position == json.size()) {
        return std::unexpected("Invalid JSON number");
    }
    if (json[position] == '0') {
        ++position;
    } else if (json[position] >= '1' && json[position] <= '9') {
        skipDigits(json, position);
    } else {
        return std::unexpected("Invalid JSON value");
    }
    if (position < json.size() && json[position] == '.') {
        ++position;
        const std::size_t fraction_start = position;
        skipDigits(json, position);
        if (position == fraction_start) {
            return std::unexpected("Invalid JSON number");
        }
    }
    if (position < json.size() && (json[position] == 'e' || json[position] == 'E')) {
        ++position;
        if (position < json.size() && (json[position] == '+' || json[position] == '-')) {
            ++position;
        }
        const std::size_t exponent_start = position;
        skipDigits(json, position);
        if (position == exponent_start) {
            return std::unexpected("Invalid JSON number");
        }
    }
    if (position == start) {
        return std::unexpected("Invalid JSON value");
    }
    return {};
}

}  // namespace

// Validate and skip exactly one JSON value without building a value tree.
// This makes it possible to retain lightweight views, e.g. skip {"a":[1,2]}
// and then slice the original input. The depth limit rejects hostile nesting.
std::expected<void, std::string> skipJsonValue(const std::string_view json, std::size_t& position,
                                               const std::size_t depth) {
    if (depth > 128) {
        return std::unexpected("JSON is nested too deeply");
    }

    skipWhitespace(json, position);
    if (position == json.size()) {
        return std::unexpected("Expected a JSON value");
    }

    if (json[position] == '"') {
        auto string = parseJsonString(json, position);
        if (!string) {
            return std::unexpected(string.error());
        }
        return {};
    }

    if (take(json, position, '{')) return walkObject(json, position, depth + 1);
    if (take(json, position, '[')) return walkArray(json, position, depth + 1);

    for (const std::string_view literal : {"true", "false", "null"}) {
        if (json.substr(position, literal.size()) == literal) {
            position += literal.size();
            return {};
        }
    }

    return skipJsonNumber(json, position);
}

std::expected<std::string, std::string> compactObject(const std::string_view value) {
    // Validate before dropping whitespace: e.g. two adjacent numbers must
    // never turn into one valid argument. Decode strings, including keys,
    // so escaped characters have the same spelling as in a fresh request.
    std::size_t end = 0;
    TRY_VOID(skipJsonValue(value, end));
    if (!trim(value).starts_with('{') || !trim(value.substr(end)).empty()) {
        return std::unexpected("Expected a single JSON object");
    }
    std::string result;
    result.reserve(end);
    for (std::size_t pos = 0; pos < end;) {
        if (value[pos] == '"') {
            TRY(text, parseJsonString(value, pos));
            appendJsonString(result, text);
        } else {
            const char byte = value[pos++];
            if (!isSpace(byte)) result += byte;
        }
    }
    return result;
}

// Locate a direct member of an object and return an unparsed view of its value.
// Example: findJsonMember("{\"ok\":true}", "ok") yields the view "true".
// A missing key is successful and represented by an empty optional.
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): the document and the key it is searched for.
JsonMember findJsonMember(const std::string_view object, const std::string_view key) {
    std::size_t position = 0;
    skipWhitespace(object, position);
    if (!take(object, position, '{')) return std::unexpected("Expected a JSON object");
    Wanted wanted{.key = key, .value = {}};
    TRY_VOID(walkObject(object, position, 0, &wanted));
    return wanted.value;
}

std::optional<std::string_view> valueAt(const std::string_view object,
                                        const std::initializer_list<std::string_view> path) {
    std::optional<std::string_view> value = object;
    for (const std::string_view name : path) {
        if (!value) break;
        value = findJsonMember(*value, name).value_or(std::nullopt);
    }
    return value;
}

std::optional<std::string> stringAt(const std::string_view object, const std::initializer_list<std::string_view> path) {
    const std::optional<std::string_view> value = valueAt(object, path);
    if (!value) return std::nullopt;
    std::size_t position = 0;
    auto text = parseJsonString(*value, position);
    if (!text) return std::nullopt;
    return std::move(*text);
}

// Read an optional string-valued member, decoding JSON escapes when present.
// Example: jsonStringMember("{\"name\":\"Ada\"}", "name") returns "Ada".
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): the document and the key it is searched for.
std::expected<std::optional<std::string>, std::string> jsonStringMember(const std::string_view object,
                                                                        const std::string_view key) {
    Reader reader(object);
    return reader.finish(reader.optionalString(key));
}

// Like jsonStringMember, but report an error when the key is absent.
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): the document and the key it is searched for.
std::expected<std::string, std::string> requiredJsonString(const std::string_view object, const std::string_view key) {
    Reader reader(object);
    return reader.finish(reader.string(key));
}

// Split a JSON array into views of its original element text.
// Example: jsonArrayElements("[1, {\"id\":2}]") returns "1" and "{\"id\":2}".
// The views remain valid only while the input array text remains alive.
std::expected<std::vector<std::string_view>, std::string> jsonArrayElements(const std::string_view array) {
    std::size_t position = 0;
    skipWhitespace(array, position);
    if (!take(array, position, '[')) return std::unexpected("Expected a JSON array");
    std::vector<std::string_view> elements;
    TRY_VOID(walkArray(array, position, 0, &elements));
    skipWhitespace(array, position);
    if (!elements.empty() && position != array.size()) return std::unexpected("Unexpected data after JSON array");
    return elements;
}

template <typename Value>
Value Reader::take(std::expected<Value, std::string> result) {
    if (result) return std::move(*result);
    fail({result.error()});
    return {};
}

void Reader::fail(const std::initializer_list<std::string_view> message) {
    if (!failed_) error_ = concat(message);
    failed_ = true;
}

std::string_view Reader::value(const std::string_view name) {
    if (failed_) return {};
    return take(scalarMember(object_, name));
}

std::optional<std::string_view> Reader::optionalValue(const std::string_view name) {
    if (failed_) return {};
    return take(findJsonMember(object_, name));
}

std::optional<std::string> Reader::optionalString(const std::string_view name) {
    const std::optional<std::string_view> member = optionalValue(name);
    if (!member) return {};
    std::size_t position = 0;
    auto text = parseJsonString(*member, position);
    if (text) return std::move(*text);
    fail({"JSON member '", name, "' is not a string"});
    return {};
}

std::string Reader::string(const std::string_view name) {
    std::optional<std::string> text = optionalString(name);
    if (!text) fail({"Missing JSON string member '", name, "'"});
    return std::move(text).value_or(std::string{});
}

std::uint64_t Reader::number(const std::string_view name) {
    const auto parsed = unsignedInteger<std::uint64_t>(value(name));
    if (!parsed) fail({"JSON member '", name, "' is not an unsigned integer"});
    return parsed.value_or(0);
}

std::optional<std::uint64_t> Reader::optionalNumber(const std::string_view name) {
    const std::optional<std::string_view> member = optionalValue(name);
    if (!member || *member == "null") return {};
    const auto parsed = unsignedInteger<std::uint64_t>(*member);
    if (!parsed) fail({"JSON member '", name, "' is not an unsigned integer"});
    return parsed;
}

std::vector<std::string_view> Reader::array(const std::string_view name) {
    const std::string_view text = value(name);
    if (failed_) return {};
    return take(jsonArrayElements(text));
}

namespace {

// Return the length of the UTF-8 character at the start of text, or 0 when it
// is not valid UTF-8. Re-encoding must give the same bytes, which rejects
// overlong forms; surrogates and values above U+10FFFF are not characters.
std::size_t utf8CharacterLength(const std::string_view text) {
    const auto lead = static_cast<unsigned char>(text[0]);
    const auto length = static_cast<std::size_t>(std::countl_one(lead));
    if (length < 2 || length > 4 || text.size() < length) return 0;
    std::uint32_t code_point = lead & (0x7fU >> length);
    for (const char byte : text.substr(1, length - 1)) {
        if ((static_cast<unsigned char>(byte) & 0xc0) != 0x80) return 0;
        code_point = (code_point << 6) | (static_cast<unsigned char>(byte) & 0x3f);
    }
    std::string encoded;
    appendUtf8(encoded, code_point);
    const bool surrogate = code_point >= 0xd800 && code_point <= 0xdfff;
    return encoded == text.substr(0, length) && !surrogate && code_point <= 0x10ffff ? length : 0;
}

}  // namespace

// Append a JSON-quoted string, escaping quotes, backslashes, and control bytes.
// A byte that is not part of valid UTF-8, such as one from a binary file,
// becomes U+FFFD, because the API rejects a request that is not UTF-8.
// Example: appending "a\nb" produces "\"a\\nb\"" in the JSON output.
void appendJsonString(std::string& json, const std::string_view value) {
    json += '"';
    for (std::size_t position = 0; position < value.size(); ++position) {
        const auto character = static_cast<unsigned char>(value[position]);
        switch (character) {
            case '"': json += "\\\""; break;
            case '\\': json += "\\\\"; break;
            case '\b': json += "\\b"; break;
            case '\f': json += "\\f"; break;
            case '\n': json += "\\n"; break;
            case '\r': json += "\\r"; break;
            case '\t': json += "\\t"; break;
            default:
                if (character < 0x20) {
                    json += "\\u00";
                    json += hex_digits[character >> 4];
                    json += hex_digits[character & 0x0f];
                } else if (character < 0x80) {
                    json += static_cast<char>(character);
                } else if (const std::size_t length = utf8CharacterLength(value.substr(position)); length > 0) {
                    json += value.substr(position, length);
                    position += length - 1;
                } else {
                    json += "\\ufffd";
                }
        }
    }
    json += '"';
}

// Return a required member as raw JSON text; use string() to decode it if needed.
std::expected<std::string_view, std::string> scalarMember(const std::string_view object, const std::string_view name) {
    auto member = findJsonMember(object, name);
    if (!member) {
        return std::unexpected(member.error());
    }
    const std::optional<std::string_view>& value = *member;
    if (!value) {
        return std::unexpected(concat({"Missing JSON member '", name, "'"}));
    }
    return *value;
}

// Decode a complete JSON string value, rejecting trailing non-whitespace data.
// Example: string("\"hello\"") returns "hello".
std::expected<std::string, std::string> string(const std::string_view value) {
    std::size_t position = 0;
    auto parsed = parseJsonString(value, position);
    if (!parsed) {
        return std::unexpected(parsed.error());
    }
    skipWhitespace(value, position);
    if (position != value.size()) {
        return std::unexpected("Expected a JSON string");
    }
    return parsed;
}

// Copy the template, writing the next value in place of each placeholder.
void detail::render(std::string& json, std::string_view text, const std::initializer_list<Value> values) {
    for (const Value& value : values) {
        const std::size_t placeholder = text.find('$');
        json += text.substr(0, placeholder);
        text.remove_prefix(placeholder + 1);
        switch (value.kind) {
            case Value::Kind::Raw: json += value.text; break;
            case Value::Kind::Quoted: appendJsonString(json, value.text); break;
            case Value::Kind::Signed: json += std::to_string(static_cast<std::int64_t>(value.number)); break;
            case Value::Kind::Unsigned: json += std::to_string(value.number); break;
            // Drop the member's name and the comma before it, just written.
            case Value::Kind::Omitted: json.resize(json.rfind(',')); break;
        }
    }
    json += text;
}

}  // namespace microcodex::json

MICROCODEX_SIZE_END
