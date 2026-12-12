#include "core/lang/arg_values.h"

#include "core/value/json.h"

#include <algorithm>
#include <cmath>
#include <optional>
#include <string>
#include <vector>

namespace libnoisemaker {
namespace {

JsString quoted(JsString text) { return utf8_to_js(json::stringify(Value(std::move(text)))); }

JsString marked(const char16_t* name) { return quoted(JsString(1, u'\0') + name); }

JsString member(const JsString& key, const JsString& encoded) { return quoted(key) + u':' + encoded; }

JsString objectText(const std::vector<JsString>& parts) {
    JsString out = u"{";
    for (size_t i = 0; i < parts.size(); ++i) {
        if (i) out += u',';
        out += parts[i];
    }
    return out + u'}';
}

// The text of a value, or nothing for undefined and a function.
std::optional<JsString> encode(const Value& value) {
    switch (value.kind()) {
        case Value::Kind::Undefined:
        case Value::Kind::Function:
            return std::nullopt;
        case Value::Kind::Null:
            return u"null";
        case Value::Kind::Bool:
            return value.as_bool() ? u"true" : u"false";
        case Value::Kind::String:
            return quoted(value.as_string());
        case Value::Kind::Number: {
            const double n = value.as_number();
            if (std::isnan(n)) return marked(u"NaN");
            if (std::isinf(n)) return marked(n > 0 ? u"Infinity" : u"-Infinity");
            if (n == 0 && std::signbit(n)) return marked(u"-0");
            return utf8_to_js(json::stringify(value));
        }
        case Value::Kind::Array: {
            JsString out = u"[";
            bool first = true;
            for (const Value& item : value.as_array()) {
                if (!first) out += u',';
                first = false;
                out += encode(item).value_or(u"null");
            }
            return out + u']';
        }
        case Value::Kind::Object: {
            std::vector<JsString> keys = value.as_object().keys();
            std::sort(keys.begin(), keys.end());
            std::vector<JsString> parts;
            for (const JsString& key : keys) {
                if (const auto encoded = encode(*value.as_object().find(key))) parts.push_back(member(key, *encoded));
            }
            return objectText(parts);
        }
        case Value::Kind::Float32Array: {
            // Its own keys are its indexes, sorted as strings.
            const std::vector<float>& elements = value.as_float32_array();
            std::vector<std::pair<JsString, double>> entries;
            for (size_t i = 0; i < elements.size(); ++i) entries.emplace_back(utf8_to_js(std::to_string(i)), elements[i]);
            std::sort(entries.begin(), entries.end());
            std::vector<JsString> parts;
            for (const auto& [key, element] : entries) parts.push_back(member(key, *encode(Value(element))));
            return objectText(parts);
        }
    }
    return std::nullopt;
}

} // namespace

JsString argValueKey(const Value& value) { return encode(value).value_or(u"null"); }

} // namespace libnoisemaker
