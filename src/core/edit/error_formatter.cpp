#include "core/edit/error_formatter.h"

#include "core/js/js_unicode.h"
#include "core/value/js_number.h"
#include "core/value/json.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

namespace libnoisemaker {
namespace {

const Value* member(const Value& object, const char16_t* key) {
    return object.is_object() ? object.as_object().find(key) : nullptr;
}

Value field(const Value& object, const char16_t* key) {
    const Value* value = member(object, key);
    return value ? *value : Value();
}

bool truthy(const Value& value) {
    switch (value.kind()) {
        case Value::Kind::Undefined:
        case Value::Kind::Null: return false;
        case Value::Kind::Bool: return value.as_bool();
        case Value::Kind::Number: return value.as_number() != 0 && !std::isnan(value.as_number());
        case Value::Kind::String: return !value.as_string().empty();
        default: return true;
    }
}

JsString text(const Value& value) {
    switch (value.kind()) {
        case Value::Kind::Undefined: return u"undefined";
        case Value::Kind::Null: return u"null";
        case Value::Kind::Bool: return value.as_bool() ? u"true" : u"false";
        case Value::Kind::Number: return js_number_to_string(value.as_number());
        case Value::Kind::String: return value.as_string();
        case Value::Kind::Array: {
            JsString result;
            const auto& array = value.as_array();
            for (size_t i = 0; i < array.size(); ++i) {
                if (i) result += u",";
                if (!array[i].is_null() && !array[i].is_undefined()) result += text(array[i]);
            }
            return result;
        }
        case Value::Kind::Function: return u"function";
        case Value::Kind::Float32Array: {
            JsString result;
            const auto& elements = value.as_float32_array();
            for (size_t i = 0; i < elements.size(); ++i) {
                if (i) result += u",";
                result += js_number_to_string(static_cast<double>(elements[i]));
            }
            return result;
        }
        case Value::Kind::Object: {
            const Value* own_to_string = value.as_object().find(u"toString");
            if (own_to_string && !own_to_string->is_function()) {
                throw std::runtime_error("Cannot convert object to primitive value");
            }
            return u"[object Object]";
        }
    }
    return {};
}

bool whitespace(char16_t unit) {
    return js::isWhiteSpace(unit) || js::isLineTerminator(unit);
}

JsString trim(JsString value) {
    size_t begin = 0;
    size_t end = value.size();
    while (begin < end && whitespace(value[begin])) ++begin;
    while (end > begin && whitespace(value[end - 1])) --end;
    return value.substr(begin, end - begin);
}

std::optional<std::pair<double, double>> parse_location(const JsString& message) {
    auto digits = [&](size_t& pos) -> double {
        const size_t begin = pos;
        while (pos < message.size() && message[pos] >= u'0' && message[pos] <= u'9') ++pos;
        if (pos == begin) return std::numeric_limits<double>::quiet_NaN();
        std::string raw;
        raw.reserve(pos - begin);
        for (size_t i = begin; i < pos; ++i) raw.push_back(static_cast<char>(message[i]));
        return std::strtod(raw.c_str(), nullptr);
    };
    for (size_t found = message.find(u"at line "); found != JsString::npos;
         found = message.find(u"at line ", found + 1)) {
        size_t pos = found + 8;
        const double line = digits(pos);
        if (std::isnan(line) || message.compare(pos, 4, u" col") != 0) continue;
        pos += 4;
        if (message.compare(pos, 4, u"umn ") == 0) pos += 4;
        else if (pos < message.size() && message[pos] == u' ') ++pos;
        else continue;
        const double col = digits(pos);
        if (!std::isnan(col)) return std::pair{line, col};
    }
    return std::nullopt;
}

size_t suffix_location_end(const JsString& value, size_t start) {
    if (value.compare(start, 8, u"at line ") != 0) return JsString::npos;
    size_t pos = start + 8;
    size_t digits = 0;
    while (pos < value.size() && value[pos] >= u'0' && value[pos] <= u'9') { ++pos; ++digits; }
    if (!digits || value.compare(pos, 4, u" col") != 0) return JsString::npos;
    pos += 4;
    if (value.compare(pos, 4, u"umn ") == 0) pos += 4;
    else if (pos < value.size() && value[pos] == u' ') ++pos;
    else return JsString::npos;
    digits = 0;
    while (pos < value.size() && value[pos] >= u'0' && value[pos] <= u'9') { ++pos; ++digits; }
    if (!digits) return JsString::npos;
    // The suffix ends the message or precedes the validator's value list.
    if (pos == value.size()) return pos;
    if (value.compare(pos, 8, u". Valid:") == 0) return pos;
    return JsString::npos;
}

JsString extract_message(const JsString& message) {
    for (size_t i = 0; i < message.size();) {
        if (!whitespace(message[i])) { ++i; continue; }
        const size_t begin = i;
        while (i < message.size() && whitespace(message[i])) ++i;
        const size_t end = suffix_location_end(message, i);
        if (end != JsString::npos) return trim(message.substr(0, begin) + message.substr(end));
    }
    return trim(message);
}

JsString padded_number(double value, size_t width) {
    JsString result = js_number_to_string(value);
    if (result.size() < width) result.insert(0, width - result.size(), u' ');
    return result;
}

std::vector<JsString> lines(const JsString& source) {
    std::vector<JsString> result;
    size_t from = 0;
    while (from <= source.size()) {
        const size_t end = source.find(u'\n', from);
        result.push_back(source.substr(from, end == JsString::npos ? JsString::npos : end - from));
        if (end == JsString::npos) break;
        from = end + 1;
    }
    return result;
}

JsString joined(const std::vector<JsString>& parts) {
    JsString result;
    for (const auto& part : parts) {
        if (!result.empty()) result += u'\n';
        result += part;
    }
    return result;
}

}  // namespace

// errorLocation: the location an error carries on its diagnostic, else the
// one its message states. Source is the text to bound a column against.
std::optional<std::pair<double, double>> error_location(const Value& error, const Value& source) {
    const Value loc = field(field(error, u"diagnostic"), u"location");
    const Value line = field(loc, u"line");
    const Value column = field(loc, u"column");
    const double max_column = source.is_string() ? static_cast<double>(source.as_string().size() + 1)
                                                : 9007199254740991.0;
    const bool safe = line.is_number() && std::isfinite(line.as_number()) && std::floor(line.as_number()) == line.as_number() &&
                      column.is_number() && std::isfinite(column.as_number()) &&
                      std::floor(column.as_number()) == column.as_number();
    if (safe && line.as_number() >= 1 && column.as_number() >= 1 && column.as_number() <= max_column)
        return std::pair{line.as_number(), column.as_number()};
    const Value message = field(error, u"message");
    return message.is_string() ? parse_location(message.as_string()) : std::nullopt;
}

bool is_dsl_syntax_error(const Value& error) {
    const Value tag = field(error, u"$js");
    if (!tag.is_string() || tag.as_string() != u"error") return false;
    const Value name = field(error, u"name");
    return name.is_string() && name.as_string() == u"SyntaxError" && error_location(error, Value()).has_value();
}

JsString format_dsl_error(const Value& source, const Value& error, const Value& options) {
    const Value message = field(error, u"message");
    if (!truthy(error)) return u"Unknown error";
    if (!message.is_string()) {
        try {
            return text(error);
        } catch (const std::runtime_error&) {
            // Object.prototype.toString.call(error)
            return error.is_array() ? u"[object Array]" : u"[object Object]";
        }
    }
    const JsString& raw = message.as_string();
    const JsString core = extract_message(raw);
    const auto location = error_location(error, source);
    if (!location || !source.is_string() || source.as_string().empty()) return u"SyntaxError: " + core;

    const Value context_option = field(options, u"contextLines");
    const double context = context_option.is_number() && std::isfinite(context_option.as_number())
        ? std::max(0.0, std::floor(context_option.as_number())) : 2.0;
    const double error_line = location->first;
    const double error_col = location->second;
    const auto source_lines = lines(source.as_string());
    const double line_count = static_cast<double>(source_lines.size());
    std::vector<JsString> parts = {
        u"SyntaxError: " + core,
        u"  --> line " + js_number_to_string(error_line) + u", column " + js_number_to_string(error_col)
    };
    // A line before the program has no source to show.
    if (error_line < 1) return joined(parts);

    // A line past the end shows the program's last lines and marks the end of
    // the program after the final one.
    const bool past_end = error_line > line_count;
    const double start = past_end ? std::max(1.0, line_count - std::max(1.0, context) + 1)
                                  : std::max(1.0, error_line - context);
    const double end = past_end ? line_count : std::min(line_count, error_line + context);
    const double marked = past_end ? line_count : error_line;
    const size_t width = js_number_to_string(end).size();
    parts.push_back({});
    for (double line = start; line <= end; line += 1) {
        parts.push_back(u"  " + padded_number(line, width) + u" | " + source_lines[static_cast<size_t>(line) - 1]);
        if (line != marked) continue;
        if (!std::isfinite(error_col) || error_col > 1000000) throw std::runtime_error("Invalid string length");
        // The "  N | " prefix, then one space per column before the reported one.
        const size_t padding = width + 5 + static_cast<size_t>(std::max(0.0, error_col - 1.0));
        parts.push_back(JsString(padding, u' ') + (past_end ? u"^-- end of program" : u"^-- error here"));
    }
    return joined(parts);
}

JsString format_compile_error(const JsString& source, const Value& error) {
    if (is_dsl_syntax_error(error)) return format_dsl_error(Value(source), error);
    const Value message = field(error, u"message");
    const Value code = field(error, u"code");
    if (code.is_undefined() && message.is_string()) {
        return message.as_string().empty() ? u"{}" : message.as_string();
    }
    JsString result;
    if (code.is_string() && code.as_string() == u"ERR_COMPILATION_FAILED") {
        const Value diagnostics = field(error, u"diagnostics");
        if (diagnostics.is_array()) {
            for (const Value& item : diagnostics.as_array()) {
                const Value severity = field(item, u"severity");
                if (!severity.is_string() || severity.as_string() != u"error") continue;
                if (!result.empty()) result += u"; ";
                const Value detail = field(item, u"message");
                result += truthy(detail) ? text(detail) : u"Unknown error";
                const Value location = field(item, u"location");
                if (truthy(location)) result += u" (line " + text(field(location, u"line")) +
                    u", col " + text(field(location, u"column")) + u")";
            }
        }
        return result.empty() ? u"Unknown compilation error" : result;
    }
    if (code.is_string() && code.as_string() == u"ERR_EXPANSION_FAILED") {
        const Value errors = field(error, u"errors");
        if (errors.is_array()) {
            for (const Value& item : errors.as_array()) {
                if (!result.empty()) result += u"; ";
                const Value detail = field(item, u"message");
                result += truthy(detail) ? text(detail) : text(item);
            }
            return result;
        }
    }
    if (code.is_string() && code.as_string() == u"ERR_SHADER_COMPILE") {
        const Value detail = field(error, u"detail");
        return truthy(detail) ? text(detail) : u"Shader compile error";
    }
    if (truthy(message)) return text(message);
    const Value detail = field(error, u"detail");
    if (truthy(detail)) return text(detail);
    if (error.is_object() || error.is_array() || error.is_null()) return utf8_to_js(json::stringify(error));
    return text(error);
}
}  // namespace libnoisemaker
