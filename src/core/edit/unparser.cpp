#include "core/edit/unparser.h"
#include "core/lang/arg_values.h"
#include "core/lang/enum_paths.h"
#include "core/lang/enums.h"
#include "core/lang/seeding.h"
#include "core/lang/string_literals.h"
#include "core/lang/validator.h"
#include "core/value/json.h"
#include "core/value/js_number.h"
#include <algorithm>
#include <cmath>
#include <functional>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <utility>

namespace libnoisemaker {

JsString format_lossless_number(double number);
JsString format_string_literal(const JsString& value);

namespace {
thread_local size_t format_depth = 0;
struct DepthGuard {
    DepthGuard() {
        if (format_depth >= 128) throw jsv::stack_overflow();
        ++format_depth;
    }
    ~DepthGuard() { --format_depth; }
};
Value field(const Value& v, const JsString& key) { return jsv::get_opt(v, key); }
bool is(const Value& v, const char16_t* type) { return jsv::strict_equals(field(v, u"type"), Value(type)); }
JsString text(const Value& v) { return jsv::to_string(v); }
Value fallback(const Value& a, const Value& b) { return jsv::truthy(a) ? a : b; }
// An own member of an object, or undefined.
bool has_own(const Value& v, const JsString& key) { return v.is_object() && v.as_object().find(key); }
Value own(const Value& v, const JsString& key) { return has_own(v, key) ? *v.as_object().find(key) : Value(); }
// The type of an argument that is DSL text already.
constexpr char16_t kRawDsl[] = u"_RawDsl";
// An element id as a string: a compiled step carries it as a string, and a
// `let` value or a parsed node as a String node.
Value element_id_value(const Value& v) {
    if (v.is_string()) return v;
    const Value value = v.is_object() && is(v, u"String") ? field(v, u"value") : Value();
    return value.is_string() ? value : Value();
}
// The namespace of a call written as from(namespace, call).
Value override_namespace(const Value& call) {
    const Value ns = field(call, u"namespace");
    return jsv::truthy(field(ns, u"fromOverride")) ? fallback(field(ns, u"resolved"), field(ns, u"name")) : Value::null();
}
JsString join_text(const std::vector<JsString>& parts, const JsString& separator) {
    JsString out;
    for (size_t i = 0; i < parts.size(); ++i) {
        if (i) out += separator;
        out += parts[i];
    }
    return out;
}
// Format a numeric field of an automation descriptor (osc, midi, audio).
// Numbers use the lossless form; other values keep their String() text.
JsString format_number_text(const Value& value) {
    return value.is_number() ? format_lossless_number(value.as_number()) : text(value);
}
JsString format_list(const Array& items, const UnparseOptions& options) {
    std::vector<JsString> parts;
    parts.reserve(items.size());
    for (const auto& item : items) parts.push_back(text(format_value(item, Value::null(), options)));
    return join_text(parts, u", ");
}
bool identifier(const JsString& s) {
    if (s.empty()) return false;
    auto letter = [](char16_t c) { return (c >= u'a' && c <= u'z') || (c >= u'A' && c <= u'Z') || c == u'_'; };
    auto tail = [&](char16_t c) { return letter(c) || (c >= u'0' && c <= u'9'); };
    if (!letter(s[0])) return false;
    for (size_t i = 1; i < s.size(); ++i)
        if (!tail(s[i])) return false;
    return true;
}
bool enum_path(const JsString& s) {
    size_t start = 0, count = 0;
    while (start < s.size()) {
        auto end = s.find(u'.', start);
        if (!identifier(s.substr(start, end == JsString::npos ? JsString::npos : end - start))) return false;
        ++count;
        if (end == JsString::npos) break;
        start = end + 1;
    }
    return count > 1;
}
// One channel of a colour as two hex digits. A value that is not a finite
// number reads as 0.
JsString hex_component(const Value& value) {
    const double channel = jsv::is_finite_number(value) ? value.as_number() : 0;
    return jsv::pad_start(jsv::number_to_hex(std::clamp(std::floor(channel * 255.0 + 0.5), 0.0, 255.0)), 2, u'0');
}
Value hex_color(const Array& items, size_t count) {
    JsString out = u"#";
    for (size_t i = 0; i < count; ++i) out += hex_component(i < items.size() ? items[i] : Value());
    return Value(out);
}
// Format an [r,g,b,a] colour back to a #RRGGBB / #RRGGBBAA literal.
JsString format_color_literal(const Value& components) {
    Array channels = components.is_array() ? components.as_array() : Array{};
    if (components.is_float32_array())
        for (float v : components.as_float32_array()) channels.emplace_back(static_cast<double>(v));
    const bool alpha = channels.size() >= 4 && jsv::is_finite_number(channels[3]) && channels[3].as_number() < 1;
    return text(hex_color(channels, alpha ? 4 : 3));
}
Value ref_type(const Value& value, const Value& spec, const Value& type) {
    if (jsv::strict_equals(type, u"surface")) {
        if (jsv::is_object_like(value)) {
            auto name = field(value, u"name");
            if (jsv::truthy(name))
                return name.is_string() && name.as_string() == u"none" ? Value(u"none")
                                                                       : Value(u"read(" + text(name) + u")");
        }
        if (value.is_string() && !value.as_string().empty()) {
            if (value.as_string() == u"none" || value.as_string().find(u'(') != JsString::npos) return value;
            return Value(u"read(" + value.as_string() + u")");
        }
        Value def = fallback(field(spec, u"default"), Value(u"inputTex"));
        return text(def) == u"none" ? Value(u"none") : Value(u"read(" + text(def) + u")");
    }
    bool volume = jsv::strict_equals(type, u"volume");
    if (volume || jsv::strict_equals(type, u"geometry")) {
        if (jsv::is_object_like(value) && jsv::truthy(field(value, u"name"))) return field(value, u"name");
        if (value.is_string() && !value.as_string().empty()) return value;
        return volume ? fallback(field(spec, u"default"), Value(u"vol0")) : field(spec, u"default");
    }
    return {};
}
Value format_array(const Array& a, const Value& type, const UnparseOptions& options) {
    bool all_numbers = std::all_of(a.begin(), a.end(), [](const Value& v) { return v.is_number(); });
    bool color = jsv::strict_equals(type, u"color");
    if (all_numbers && a.size() == 2) return Value(u"vec2(" + format_list(a, options) + u")");
    if (all_numbers && a.size() == 3)
        return color ? hex_color(a, 3) : Value(u"vec3(" + format_list(a, options) + u")");
    if (all_numbers && a.size() == 4) {
        // A hex color holds channels from 0 to 1; other finite values keep
        // their digits in vec4(...).
        const auto in_range = [](const Value& v) { return v.as_number() >= 0 && v.as_number() <= 1; };
        if (std::all_of(a.begin(), a.end(), jsv::is_finite_number) && !std::all_of(a.begin(), a.end(), in_range))
            return Value(u"vec4(" + format_list(a, options) + u")");
        return hex_color(a, 4);
    }
    if (color && a.size() >= 3) return hex_color(a, 3);
    Array head;
    for (size_t i = 0; i < std::min<size_t>(3, a.size()); ++i) head.push_back(a[i]);
    return Value(u"vec3(" + format_list(head, options) + u")");
}
template <size_t N>
JsString indexed_name(const char16_t* const (&names)[N], const Value& index, const char16_t* fallback_name) {
    const double n = index.is_number() ? index.as_number() : -1;
    return n >= 0 && n < static_cast<double>(N) && std::floor(n) == n ? names[static_cast<size_t>(n)] : fallback_name;
}
Value format_oscillator(const Value& v) {
    static const char16_t* names[] = {u"sine", u"tri", u"saw", u"sawInv", u"square", u"noise1d", u"noise2d"};
    Value ast = field(v, u"_ast");
    if (is(ast, u"Oscillator")) return format_let_expr(ast);
    Value kind = jsv::get(v, u"oscType");
    if (is(kind, u"Member") || is(kind, u"Ident") || is(kind, u"Number")) return format_let_expr(v);
    JsString name = indexed_name(names, kind, u"sine");
    std::vector<JsString> parts{u"type: " + name};
    for (const auto& [key, def] : std::initializer_list<std::pair<const char16_t*, double>>{
             {u"min", 0}, {u"max", 1}, {u"speed", 1}, {u"offset", 0}, {u"seed", 1}}) {
        Value val = jsv::get(v, key);
        // Only the noise kinds (5 and 6) read the seed.
        bool seeded = jsv::strict_equals(kind, Value(5)) || jsv::strict_equals(kind, Value(6));
        if (!jsv::strict_equals(val, Value(def)) && (JsString(key) != u"seed" || seeded))
            parts.push_back(JsString(key) + u": " + format_number_text(val));
    }
    return Value(u"osc(" + join_text(parts, u", ") + u")");
}
Value format_midi(const Value& v) {
    static const char16_t* names[] = {u"noteChange", u"gateNote", u"gateVelocity", u"triggerNote",
                                      u"velocity",   u"cc",       u"cc14",         u"nrpn",
                                      u"pitchBend",  u"pressure", u"polyPressure"};
    Value channel = jsv::get(v, u"channel"), zone = jsv::get(v, u"zone");
    if ((jsv::truthy(channel) && jsv::is_object_like(channel)) || (jsv::truthy(zone) && jsv::is_object_like(zone)))
        return format_let_expr(v);
    Value ast = field(v, u"_ast");
    if (is(ast, u"Midi")) return format_let_expr(ast);
    std::vector<JsString> parts;
    if (!zone.is_undefined())
        parts.push_back(u"zone: " + JsString(jsv::strict_equals(zone, 0) ? u"lower" : u"upper"));
    else
        parts.push_back(u"channel: " + text(channel));
    Value members = jsv::get(v, u"members");
    if (!members.is_undefined()) parts.push_back(u"members: " + text(members));
    Value mode = jsv::get(v, u"mode");
    JsString mode_name = indexed_name(names, mode, u"velocity");
    if (mode_name != u"velocity") parts.push_back(u"mode: " + mode_name);
    for (const char16_t* key : {u"cc", u"nrpn"}) {
        Value x = jsv::get(v, key);
        if (!x.is_undefined()) parts.push_back(JsString(key) + u": " + text(x));
    }
    for (const auto& [key, def] :
         std::initializer_list<std::pair<const char16_t*, double>>{{u"min", 0}, {u"max", 1}, {u"sensitivity", 1}}) {
        Value x = jsv::get(v, key);
        if (!jsv::strict_equals(x, Value(def))) parts.push_back(JsString(key) + u": " + format_number_text(x));
    }
    for (const char16_t* key : {u"name", u"id"}) {
        Value x = jsv::get(v, key);
        if (x.is_string() && !x.as_string().empty())
            parts.push_back(JsString(key) + u": " + jsv::quote_json_string(x.as_string()));
    }
    return Value(u"midi(" + join_text(parts, u", ") + u")");
}
Value format_audio(const Value& v) {
    static const char16_t* names[] = {u"low", u"mid", u"high", u"vol", u"raw"};
    Value band = jsv::get(v, u"band");
    if (jsv::truthy(band) && jsv::is_object_like(band)) return format_let_expr(v);
    Value ast = field(v, u"_ast");
    if (is(ast, u"Audio")) return format_let_expr(ast);
    std::vector<JsString> parts{u"band: " + indexed_name(names, band, u"low")};
    for (const auto& [key, def] : std::initializer_list<std::pair<const char16_t*, double>>{{u"min", 0}, {u"max", 1}}) {
        Value x = jsv::get(v, key);
        if (!jsv::strict_equals(x, Value(def))) parts.push_back(JsString(key) + u": " + format_number_text(x));
    }
    Value channel = jsv::get(v, u"channel");
    if (channel.is_number() && std::floor(channel.as_number()) == channel.as_number() && channel.as_number() >= 1)
        parts.push_back(u"channel: " + text(channel));
    for (const char16_t* key : {u"name", u"id"}) {
        Value x = jsv::get(v, key);
        if (x.is_string() && !x.as_string().empty())
            parts.push_back(JsString(key) + u": " + jsv::quote_json_string(x.as_string()));
    }
    return Value(u"audio(" + join_text(parts, u", ") + u")");
}
Value format_object(const Value& value, const Value& spec, const UnparseOptions& options) {
    Value ast = field(value, u"_ast");
    if (is(value, u"String")) {
        Value raw = jsv::get(value, u"value");
        if (raw.is_null() || raw.is_undefined()) throw jsv::cannot_read(raw, u"includes");
        if (!raw.is_string()) throw jsv::not_a_function(u"value.includes");
        return Value(format_string_literal(raw.as_string()));
    }
    if (is(value, u"Oscillator") || jsv::strict_equals(field(value, u"oscillator"), Value(true)))
        return format_oscillator(value);
    if (is(value, u"Midi")) return format_midi(value);
    if (is(value, u"Audio")) return format_audio(value);
    if (is(ast, u"Oscillator")) return format_oscillator(value);
    if (is(ast, u"Midi")) return format_midi(value);
    if (is(ast, u"Audio")) return format_audio(value);
    if (is(value, u"Read") || is(value, u"Read3D")) {
        // Positional form without an `_id`, keyword form with one.
        const bool volume = is(value, u"Read3D");
        const Value id = element_id_value(field(value, u"_id"));
        const auto target = [&](const char16_t* key) {
            const Value node = field(value, key);
            return (id.is_string() ? JsString(key) + u": " : JsString()) + text(fallback(field(node, u"name"), node));
        };
        std::vector<JsString> parts;
        if (id.is_string()) parts.push_back(u"_id: " + format_string_literal(id.as_string()));
        parts.push_back(target(volume ? u"tex3d" : u"surface"));
        if (volume && jsv::truthy(field(value, u"geo"))) parts.push_back(target(u"geo"));
        return Value((volume ? u"read3d(" : u"read(") + join_text(parts, u", ") + u")");
    }
    for (const char16_t* kind : {u"OutputRef", u"SourceRef", u"VolRef", u"GeoRef"})
        if (is(value, kind)) return field(value, u"name");
    if (is(value, u"Member")) {
        Value path = field(value, u"path");
        if (path.is_null() || path.is_undefined()) throw jsv::cannot_read(path, u"join");
        if (!path.is_array()) throw jsv::not_a_function(u"value.path.join");
        return Value(jsv::join(path.as_array(), u"."));
    }
    if (is(value, u"Number")) return format_value(field(value, u"value"), spec, options);
    if (is(value, u"Boolean")) return Value(jsv::truthy(field(value, u"value")) ? u"true" : u"false");
    Value kind = field(value, u"kind");
    if (jsv::strict_equals(kind, u"output") || jsv::strict_equals(kind, u"feedback") ||
        jsv::strict_equals(kind, u"source")) {
        Value name = field(value, u"name");
        return jsv::strict_equals(field(spec, u"type"), u"surface") ? Value(u"read(" + text(name) + u")") : name;
    }
    Value length = field(value, u"length");
    if (length.is_number()) {
        double n = length.as_number();
        n = (std::isnan(n) || n <= 0) ? 0 : std::min(std::trunc(n), 9007199254740991.0);
        if (n > 4294967295.0) throw JsError(u"RangeError", u"Invalid array length");
        if (n >= 2 && n <= 4) {
            Array a;
            for (size_t i = 0; i < static_cast<size_t>(n); ++i)
                a.push_back(field(value, utf8_to_js(std::to_string(i))));
            if (std::all_of(a.begin(), a.end(), [](const Value& x) { return x.is_number(); })) {
                // Short vectors keep the numbers' own text here.
                const Value type = field(spec, u"type");
                if (a.size() == 4 || (a.size() == 3 && jsv::strict_equals(type, u"color")))
                    return format_array(a, type, options);
                return Value((a.size() == 2 ? u"vec2(" : u"vec3(") + jsv::join(a, u", ") + u")");
            }
        }
    }
    return Value(jsv::to_string(value));
}
void merge_enums(Object& target, const Value& source) {
    if (!source.is_object()) return;
    for (const auto& key : source.as_object().keys()) {
        if (key == u"__proto__" || key == u"constructor" || key == u"prototype") continue;
        Value value = *source.as_object().find(key);
        Value existing = target.has(key) ? *target.find(key) : Value();
        if (value.is_object() && existing.is_object() && !value.as_object().has(u"type")) {
            Object nested = existing.as_object();
            merge_enums(nested, value);
            target.set(key, Value(nested));
        } else
            target.set(key, value);
    }
}
}
// A caller may name the enum tree instead of passing it: the host tree is the
// standard enums merged with the project's.
Value normalised_enums(const Value& enums, const EffectRegistry& registry) {
    if (!jsv::is_object_like(enums)) return enums;
    const Value named = field(enums, u"$enums");
    if (!named.is_string()) return enums;
    Object merged = registry.enums().std().raw().as_object();
    if (named.as_string() == u"host") merge_enums(merged, registry.enums().project().raw());
    return Value(merged);
}
UnparseOptions UnparseOptions::from_value(const Value& source, const EffectRegistry* reg) {
    UnparseOptions o;
    o.registry = reg;
    o.enums = field(source, u"enums");
    o.omit_search_directive = field(source, u"omitSearchDirective");
    o.multiline_kwargs = field(source, u"multilineKwargs");
    o.indent = field(source, u"indent");
    o.specs = field(source, u"specs");
    o.schema_specs = field(source, u"schemaSpecs");
    o.lookup_spec = field(source, u"getEffectDef");
    o.custom_formatter_spec = field(source, u"customFormatter");
    Value legacy = field(source, u"$legacyFormatter");
    if (!legacy.is_undefined()) {
        o.enums = Value();
        o.omit_search_directive = Value();
        o.multiline_kwargs = Value();
        o.indent = Value();
        o.specs = Value();
        o.schema_specs = Value();
        o.lookup_spec = Value();
        o.custom_formatter_spec = legacy;
    }
    if (reg && o.enums.is_object()) {
        auto name = field(o.enums, u"$enums");
        if (name.is_string()) {
            if (name.as_string() == u"host") {
                Object merged = reg->enums().std().raw().as_object();
                merge_enums(merged, reg->enums().project().raw());
                o.enums = Value(merged);
            } else
                o.enums = reg->enums().std().raw();
        }
    }
    if (reg && field(o.lookup_spec, u"kind").is_string()) {
        Value spec = o.lookup_spec;
        o.get_effect_def = [reg, spec](const Value& name, const Value& ns) -> Value {
            auto kind = field(spec, u"kind");
            if (kind.as_string() == u"constant") return field(spec, u"def");
            if (kind.as_string() == u"map") return field(field(spec, u"defs"), text(name));
            if (kind.as_string() == u"ops") {
                Value found = jsv::member(field(reg->dumpSummaryValue(), u"ops"), jsv::to_property_key(name));
                return jsv::truthy(found) ? found : Value::null();
            }
            if (!name.is_string()) return kind.as_string() == u"registrySimple" ? Value() : Value::null();
            JsString key = name.as_string();
            Value direct = reg->getEffectValue(key);
            if (direct.is_object()) return direct;
            auto dot = key.find(u'.');
            if (dot != JsString::npos) {
                direct = reg->getEffectValue(key.substr(0, dot) + u"/" + key.substr(dot + 1));
                if (direct.is_object()) return direct;
            }
            if (jsv::truthy(ns)) {
                JsString prefix = text(ns);
                direct = reg->getEffectValue(prefix + u"/" + key);
                if (direct.is_object()) return direct;
                direct = reg->getEffectValue(prefix + u"." + key);
                if (direct.is_object()) return direct;
            }
            return kind.as_string() == u"registrySimple" ? Value() : Value::null();
        };
    }
    if (reg && jsv::strict_equals(field(o.custom_formatter_spec, u"kind"), Value(u"formatValue"))) {
        Object config;
        config.set(u"enums", field(o.custom_formatter_spec, u"enums"));
        UnparseOptions nested = UnparseOptions::from_value(Value(config), reg);
        o.custom_formatter = [nested](const Value& value, const Value& spec) -> Value {
            return format_value(value, spec, nested);
        };
    }
    return o;
}
// True when the lexer scan of `"value"` or `'value'` stops at the closing
// quote. The scan stops at an unescaped quote or newline, and a backslash
// always takes the next character with it.
bool quoted_scan_ends_at_close(const JsString& value, char16_t quote) {
    JsString scan = value;
    scan.push_back(quote);
    size_t i = 0;
    while (i < scan.size() && scan[i] != quote && scan[i] != u'\n') {
        i += scan[i] == u'\\' && i + 1 < scan.size() ? 2 : 1;
    }
    return i == value.size();
}

// The first quote form whose literal the lexer reads back as `value`, or
// an empty string. Triple quotes come first for multi-line values.
JsString string_quote_for(const JsString& value) {
    bool multiline = value.find(u'\n') != JsString::npos;
    std::vector<JsString> forms =
        multiline ? std::vector<JsString>{u"\"\"\"", u"\"", u"'"} : std::vector<JsString>{u"\"", u"'", u"\"\"\""};
    for (const JsString& form : forms) {
        bool holds;
        if (form == u"\"\"\"") {
            // The scan stops at the first `"""`, so it must sit at the end.
            JsString probe = value;
            probe += form;
            holds = probe.find(u"\"\"\"") == value.size();
        } else {
            holds = quoted_scan_ends_at_close(value, form[0]);
        }
        if (holds) return form;
    }
    return JsString();
}

// Format a string value as a DSL string literal. The lexer keeps the
// content of a string literal as written and does not decode escapes, so
// the value is written back with the content that the lexer reads as the
// same value. A value that no quote form holds gets a backslash before
// each double quote and newline that would end a double-quoted string,
// and before a last lone backslash.
JsString format_string_literal(const JsString& value) {
    JsString content = value;
    if (string_quote_for(content).empty()) {
        content.clear();
        for (size_t i = 0; i < value.size(); ++i) {
            char16_t ch = value[i];
            if (ch == u'\\') {
                if (i + 1 < value.size()) {
                    content.push_back(u'\\');
                    content.push_back(value[++i]);
                } else {
                    content += u"\\\\";
                }
            } else if (ch == u'"' || ch == u'\n') {
                content.push_back(u'\\');
                content.push_back(ch);
            } else {
                content.push_back(ch);
            }
        }
    }
    const JsString quote = string_quote_for(content);
    return quote + content + quote;
}

JsString format_lossless_number(double number) {
    if (std::isnan(number)) return utf8_to_js("0 / 0");
    if (number == std::numeric_limits<double>::infinity()) return utf8_to_js("1 / 0");
    if (number == -std::numeric_limits<double>::infinity()) return utf8_to_js("-1 / 0");
    if (number == 0.0 && std::signbit(number)) return utf8_to_js("-0");
    std::string s = js_to_utf8(js_number_to_string(number));
    auto e = s.find_first_of("eE");
    if (e == std::string::npos) return utf8_to_js(s);
    std::string coefficient = s.substr(0, e);
    int exponent = std::stoi(s.substr(e + 1));
    bool negative = !coefficient.empty() && coefficient[0] == '-';
    if (negative) coefficient.erase(0, 1);
    auto dot = coefficient.find('.');
    int index = static_cast<int>(dot == std::string::npos ? coefficient.size() : dot) + exponent;
    if (dot != std::string::npos) coefficient.erase(dot, 1);
    std::string out = negative ? "-" : "";
    if (index <= 0)
        out += "0." + std::string(-index, '0') + coefficient;
    else if (index >= static_cast<int>(coefficient.size()))
        out += coefficient + std::string(index - coefficient.size(), '0');
    else
        out += coefficient.substr(0, index) + "." + coefficient.substr(index);
    return utf8_to_js(out);
}
JsString format_lossless_value(const Value& value) {
    if (value.is_number()) return format_lossless_number(value.as_number());
    JsString source = jsv::to_string(value);
    if (source.find_first_of(u"eE") == JsString::npos) return source;
    // The reference lowercases the whole string before splitting on 'e'.
    for (char16_t& c : source) if (c >= u'A' && c <= u'Z') c = char16_t(c + 32);
    const size_t e = source.find(u'e');
    JsString coefficient = source.substr(0, e);
    // JavaScript split('e') uses only the first exponent field.
    const size_t next_e = source.find(u'e', e + 1);
    const JsString exponent_text = source.substr(e + 1, next_e == JsString::npos ? JsString::npos : next_e - e - 1);
    const double exponent = jsv::to_number(Value(exponent_text));
    const bool negative = !coefficient.empty() && coefficient[0] == u'-';
    if (negative) coefficient.erase(0, 1);
    const size_t dot = coefficient.find(u'.');
    const size_t integer_size = dot == JsString::npos ? coefficient.size() : dot;
    if (dot != JsString::npos) {
        const size_t next_dot = coefficient.find(u'.', dot + 1);
        coefficient = coefficient.substr(0, dot) + coefficient.substr(dot + 1, next_dot - dot - 1);
    }
    const double decimal_index = static_cast<double>(integer_size) + exponent;
    const JsString sign = negative ? u"-" : u"";
    if (decimal_index <= 0)
        return sign + u"0." + jsv::repeat(u"0", -decimal_index) + coefficient;
    if (decimal_index >= static_cast<double>(coefficient.size()))
        return sign + coefficient + jsv::repeat(u"0", decimal_index - coefficient.size());
    // JavaScript slice treats NaN as index zero.
    const size_t index = std::isnan(decimal_index) ? 0 : static_cast<size_t>(decimal_index);
    return sign + coefficient.substr(0, index) + u"." + coefficient.substr(index);
}
namespace {
// The standard enum tables the DSL always knows (lang/enums.js), the fallback
// a project registry extends.
const Object& standard_enums(const UnparseOptions& options) {
    static const Enums standard;
    static const EffectRegistry* cachedRegistry = nullptr;
    static Object cached;
    if (!options.registry) {
        static const Object plain = Object(standard.std().raw().as_object());
        return plain;
    }
    if (cachedRegistry != options.registry) {
        Object merged = Object(standard.std().raw().as_object());
        merge_enums(merged, options.registry->enums().project().raw());
        cached = merged;
        cachedRegistry = options.registry;
    }
    return cached;
}
}
Value format_value(const Value& value, const Value& spec, const UnparseOptions& options, const Value& source_form) {
    DepthGuard guard;
    if (jsv::strict_equals(field(value, u"kind"), u"temp") && options.format_temp)
        return options.format_temp(field(value, u"index"));
    if (options.custom_formatter) {
        Value custom = options.custom_formatter(value, spec);
        if (!custom.is_null() && !custom.is_undefined()) return custom;
    }
    if (value.is_null() || value.is_undefined()) return Value(u"null");
    Value type = field(spec, u"type");
    if (jsv::strict_equals(type, u"vec4") && jsv::strict_equals(field(field(spec, u"ui"), u"format"), u"vector")) {
        Array items;
        if (value.is_array() && value.as_array().size() == 4 &&
            std::all_of(value.as_array().begin(), value.as_array().end(), jsv::is_finite_number))
            items = value.as_array();
        else if (value.is_float32_array() && value.as_float32_array().size() == 4 &&
                 std::all_of(value.as_float32_array().begin(), value.as_float32_array().end(),
                             [](float v) { return std::isfinite(v); }))
            for (float v : value.as_float32_array()) items.emplace_back(static_cast<double>(v));
        if (items.size() == 4) {
            std::vector<JsString> parts;
            for (const auto& v : items) parts.push_back(format_lossless_number(v.as_number()));
            return Value(u"[" + join_text(parts, u", ") + u"]");
        }
    }
    if (jsv::strict_equals(source_form, u"array") && (value.is_array() || value.is_float32_array())) {
        Array items = value.is_array() ? value.as_array() : Array{};
        if (value.is_float32_array())
            for (float v : value.as_float32_array()) items.emplace_back(static_cast<double>(v));
        return Value(u"[" + format_list(items, options) + u"]");
    }
    if (jsv::is_object_like(value) && jsv::truthy(field(value, u"_varRef"))) return field(value, u"_varRef");
    Value ast = field(value, u"_ast");
    if (is(ast, u"Ident")) return field(ast, u"name");
    // Arrow-function arguments compile to {fn} objects that keep their
    // parser Func node, which carries the let name when one was used.
    if (is(ast, u"Func")) return format_let_expr(ast, options);
    if (value.is_bool()) return Value(value.as_bool() ? u"true" : u"false");
    // A typed slot writes its choice by bare name; the enum the parameter
    // declares gives the value its meaning.
    Value slot_enum = field(spec, u"enum");
    if (!jsv::truthy(slot_enum)) slot_enum = field(spec, u"enumPath");
    const Value choices_spec = field(spec, u"choices");
    static const Object no_registry;
    const Object& registry = jsv::is_object_like(options.enums) ? options.enums.as_object() : no_registry;
    const Value table = enum_paths::parameter_choices(slot_enum, choices_spec, registry, standard_enums(options));
    if (table.is_object() && (value.is_number() || value.is_string())) {
        for (const JsString& name : table.as_object().keys())
            if (jsv::strict_equals(enum_paths::choice_value(table, name), value) &&
                enum_paths::is_bare_name(name))
                return Value(name);
        if (value.is_string()) {
            Array segments;
            for (const JsString& segment : JsText(value.as_string()).split(u'.', false)) segments.push_back(Value(segment));
            Object member;
            member.set(u"type", Value(u"Member"));
            member.set(u"path", Value(segments));
            const Value bare = enum_paths::bare_member_name(Value(member), slot_enum, choices_spec, registry, standard_enums(options));
            if (!bare.is_undefined()) return bare;
        }
    }
    if (is(value, u"Member")) {
        const Value bare = enum_paths::bare_member_name(value, slot_enum, choices_spec, registry, standard_enums(options));
        if (!bare.is_undefined()) return bare;
        const Value path = field(value, u"path");
        if (path.is_undefined()) throw jsv::cannot_read(Value(), u"join");
        if (!path.is_array()) throw jsv::not_a_function(u"value.path.join");
        return Value(jsv::join(path.as_array(), u"."));
    }
    if (jsv::strict_equals(type, u"surface") || jsv::strict_equals(type, u"volume") ||
        jsv::strict_equals(type, u"geometry"))
        return ref_type(value, spec, type);
    if (jsv::strict_equals(type, u"member") || jsv::strict_equals(type, u"palette")) return value;
    if (jsv::is_object_like(value)) {
        if (is(value, u"Oscillator") || jsv::strict_equals(field(value, u"oscillator"), Value(true)))
            return format_oscillator(value);
        if (is(value, u"Midi")) return format_midi(value);
        if (is(value, u"Audio")) return format_audio(value);
    }
    if (value.is_number()) return Value(format_lossless_number(value.as_number()));
    if (value.is_string()) {
        const auto& s = value.as_string();
        // A hex color literal stays unquoted unless the parameter is a string.
        const auto hex_digit = [](char16_t c) {
            return (c >= u'0' && c <= u'9') || (c >= u'a' && c <= u'f') || (c >= u'A' && c <= u'F');
        };
        if (!jsv::strict_equals(type, u"string") && (s.size() == 4 || s.size() == 7 || s.size() == 9) && s[0] == u'#'
            && std::all_of(s.begin() + 1, s.end(), hex_digit))
            return value;
        bool quoted = jsv::strict_equals(type, u"string") || (!identifier(s) && !enum_path(s));
        if (quoted) return Value(format_string_literal(s));
        return value;
    }
    if (value.is_array()) return format_array(value.as_array(), type, options);
    if (value.is_float32_array()) {
        Array items;
        for (float v : value.as_float32_array()) items.emplace_back(static_cast<double>(v));
        return format_array(items, type, options);
    }
    if (value.is_object()) return format_object(value, spec, options);
    return Value(jsv::to_string(value));
}
namespace {
// An effect expression in a binding needs the AST writer for the whole chain,
// including sibling arguments. Ordinary bindings stay on the host formatter.
bool is_ast_expression(const Value& arg) {
    for (const char16_t* type : {u"Call", u"Chain", u"Ident", u"Random", u"Binary", u"Unary", u"ArrayLiteral"})
        if (is(arg, type)) return true;
    return false;
}
bool has_ast_expression(const Value& call) {
    if (!is(call, u"Call")) return false;
    const Value args = field(call, u"args");
    if (args.is_array() && std::any_of(args.as_array().begin(), args.as_array().end(), is_ast_expression)) return true;
    const Array kwargs = jsv::values(fallback(field(call, u"kwargs"), Value(Object{})));
    return std::any_of(kwargs.begin(), kwargs.end(), is_ast_expression);
}
Value format_let_binding(const Value& expr, const UnparseOptions& options) {
    bool has_expression = has_ast_expression(expr);
    if (is(expr, u"Chain")) {
        const Value chain = field(expr, u"chain");
        if (chain.is_null() || chain.is_undefined()) throw jsv::cannot_read(chain, u"some");
        if (!chain.is_array()) throw jsv::not_a_function(u"calls.some");
        has_expression = std::any_of(chain.as_array().begin(), chain.as_array().end(), has_ast_expression);
    }
    if (!has_expression) return format_let_expr(expr, options);
    UnparseOptions expression_options = options;
    expression_options.let_arguments = true;
    return format_let_expr(expr, expression_options);
}
// Whether a formatted value only repeats the parameter's default.
bool repeats_default(const Value& formatted, const Value& spec, const Value& default_spec, const UnparseOptions& options) {
    const Value def = field(default_spec, u"default");
    if (def.is_undefined()) return false;
    const Value formatted_default = format_value(def, spec, options);
    // For surface params, 'none' is explicit when set (so the expander binds
    // the blank texture), unless the default is 'none'.
    const bool explicit_none = jsv::strict_equals(field(spec, u"type"), u"surface") &&
                               jsv::strict_equals(formatted, u"none") && !jsv::strict_equals(formatted_default, u"none");
    return jsv::strict_equals(formatted, formatted_default) && !explicit_none;
}
}

namespace {
// lang/enumPaths.js enumArguments: the typed slot each argument of a call
// fills, keyed by keyword name or positional index. The unparser writes a
// typed member by its short name in the slot that gives it meaning.
struct EnumSlot {
    bool positional = false;
    std::size_t index = 0;
    JsString key;
    Value spec;
};
Value descriptor_spec(const Value& call, const JsString& field_name) {
    const Value type = field(call, u"type");
    if (!type.is_string()) return Value();
    const Value name = enum_paths::descriptor_field(type.as_string(), field_name);
    if (name.is_undefined()) return Value();
    Object spec;
    spec.set(u"enum", Value(name));
    return Value(spec);
}
Value typed_spec(const ParamDef& def) {
    Object spec;
    if (def.hasEnumPath()) spec.set(u"enum", def.enumPath.raw());
    if (def.hasChoices()) spec.set(u"choices", def.choicesValue.raw());
    return Value(spec);
}
std::vector<EnumSlot> enum_arguments(const Value& call, const Value& search_order, const UnparseOptions& options) {
    std::vector<EnumSlot> slots;
    const Value type = field(call, u"type");
    if (type.is_string() && enum_paths::is_descriptor(type.as_string())) {
        for (const char16_t* name : {u"oscType", u"mode", u"zone", u"band"}) {
            const Value spec = descriptor_spec(call, JsString(name));
            if (!spec.is_undefined()) slots.push_back({false, 0, JsString(name), spec});
        }
        return slots;
    }
    if (!is(call, u"Call")) return slots;
    const JsString name = text(field(call, u"name"));
    Value order = field(field(call, u"namespace"), u"searchOrder");
    if (!order.is_array()) order = search_order;
    if (!order.is_array()) return slots;
    for (const Value& ns : order.as_array()) {
        const JsString op = text(ns) + u"." + name;
        const OpSpec* ospec = options.registry ? options.registry->getOp(op) : nullptr;
        if (!ospec) continue;
        const Value aliases = options.registry ? options.registry->paramAliasesValue(op) : Value();
        const Value kwargs = fallback(field(call, u"kwargs"), Value(Object{}));
        std::set<JsString> filled;
        if (kwargs.is_object())
            for (const auto& [key, value] : jsv::entries(kwargs)) {
                JsString canonical = key;
                const Value alias = own(aliases, key);
                if (alias.is_string()) canonical = alias.as_string();
                filled.insert(canonical);
                for (const ParamDef& def : ospec->args)
                    if (def.name == canonical) {
                        if (def.hasEnumPath() || def.hasChoices())
                            slots.push_back({false, 0, canonical, typed_spec(def)});
                        break;
                    }
            }
        const Value args = field(call, u"args");
        const bool by_index = jsv::truthy(field(call, u"positionalsByIndex"));
        std::size_t index = 0;
        if (args.is_array())
            for (const ParamDef& def : ospec->args) {
                if (index >= args.as_array().size()) break;
                if (filled.contains(def.name) && !by_index) continue;
                if (def.hasEnumPath() || def.hasChoices()) slots.push_back({true, index, JsString(), typed_spec(def)});
                ++index;
            }
        break;
    }
    return slots;
}
// A literal typed by its slot, or undefined. The unparser asks before it
// formats the node as a value.
Value slot_spec(const std::vector<EnumSlot>& slots, bool positional, std::size_t index, const JsString& key) {
    for (const EnumSlot& slot : slots)
        if (slot.positional == positional && (positional ? slot.index == index : slot.key == key)) return slot.spec;
    return Value();
}
}
JsString unparse_call(const Value& call, const UnparseOptions& options) {
    Value name = jsv::get(call, u"name");
    std::vector<JsString> parts;
    bool multiline = !jsv::strict_equals(options.multiline_kwargs, Value(false));
    double base = jsv::is_finite_number(options.indent) ? options.indent.as_number() : 0;
    JsString parent_indent = jsv::repeat(u" ", std::max(0.0, base));
    JsString child_indent = jsv::repeat(u" ", std::max(0.0, base + 2));
    // Let declarations retain parser nodes. The host's value formatter works
    // on compiled parameters, so a binding's expressions are written as DSL.
    const Value search_order = field(options.lookup_spec, u"searchNamespaces");
    const std::vector<EnumSlot> slots = enum_arguments(call, search_order, options);
    const Object enums = jsv::is_object_like(options.enums) ? Object(options.enums.as_object()) : Object();
    const auto format_argument = [&](const Value& value, const Value& spec, const Value& source_form = Value()) {
        if (is(value, u"Color") && (options.let_arguments || field(value, u"value").is_array()))
            return Value(format_color_literal(field(value, u"value")));
        if (is(value, u"Member")) {
            // A member in its typed slot takes the slot's short name.
            Value slot_enum = field(spec, u"enum");
            if (!jsv::truthy(slot_enum)) slot_enum = field(spec, u"enumPath");
            const Value bare = enum_paths::bare_member_name(value, slot_enum, field(spec, u"choices"), enums, standard_enums(options));
            if (!bare.is_undefined()) return Value(jsv::to_string(bare));
        }
        if (jsv::truthy(field(value, u"type")))
            for (const char16_t* node_type : {u"Random", u"Binary", u"Unary", u"ArrayLiteral"})
                if (is(value, node_type)) return format_let_expr(value, options, spec);
        if (options.let_arguments && jsv::truthy(field(value, u"type"))) return format_let_expr(value, options, spec);
        return format_value(value, spec, options, source_form);
    };
    // Source-preserved positional arguments that must precede keywords.
    const Value leading = field(call, u"leadingArgs");
    if (jsv::truthy(leading))
        for (const auto& arg : jsv::iterate(leading, u"call.leadingArgs")) parts.push_back(text(format_argument(arg, Value::null())));
    Value kwargs = jsv::get(call, u"kwargs");
    // The element id goes first among the keywords
    const Value element_id = element_id_value(field(kwargs, u"_id"));
    if (element_id.is_string()) parts.push_back(u"_id: " + format_string_literal(element_id.as_string()));
    const Value random_sources = field(call, u"randomSources"), inherited_seeds = field(call, u"inheritedSeeds");
    const Value authored_seeds = field(call, u"authoredSeeds"), keep_keys = field(call, u"keepKeys");
    const auto includes = [](const Value& list, const JsString& key) {
        return list.is_array() && std::any_of(list.as_array().begin(), list.as_array().end(),
                                              [&](const Value& item) { return jsv::strict_equals(item, Value(key)); });
    };
    size_t kwarg_count = jsv::truthy(kwargs) ? jsv::keys(kwargs).size() : 0;
    if (kwarg_count)
        for (const auto& [key, value] : jsv::entries(kwargs)) {
            // An override of null or undefined removes the id
            if (key == u"_id" && (element_id.is_string() || value.is_null() || value.is_undefined())) continue;
            // Migrated draw-key origin for merged effects stays quoted like _id
            if (key == u"_drawOp") {
                const Value origin = element_id_value(value);
                if (origin.is_string()) parts.push_back(u"_drawOp: " + format_string_literal(origin.as_string()));
                continue;
            }
            // Skip _skip: false, unless it overrides a let that skips
            if (key == u"_skip" && jsv::strict_equals(value, Value(false)) && !jsv::truthy(field(call, u"writeSkipFalse")))
                continue;
            // An inherited effect seed is drawn from the program seed; the
            // source never holds it.
            if (jsv::truthy(own(inherited_seeds, key))) continue;
            // A value drawn by a random call is written as the call.
            if (const Value random = own(random_sources, key); jsv::truthy(random)) {
                UnparseOptions source_options = options;
                source_options.let_arguments = true;
                parts.push_back(key + u": " + text(format_let_expr(random, source_options)));
                continue;
            }
            const Value schema_spec = own(options.schema_specs, key);
            Value spec = fallback(own(options.specs, key), slot_spec(slots, false, 0, key));
            // The effect's own parameter spec types the value when the call
            // carries no spec of its own.
            if (!jsv::truthy(spec) && (jsv::truthy(field(schema_spec, u"choices"))
                                       || jsv::truthy(field(schema_spec, u"enum"))
                                       || jsv::truthy(field(schema_spec, u"enumPath"))))
                spec = schema_spec;
            Value default_spec = jsv::truthy(spec) ? spec : schema_spec;
            const Value formatted = format_argument(value, spec, own(field(call, u"argSources"), key));
            // An authored seed is kept in a program with a seed directive,
            // where leaving it out would make the effect inherit the program
            // seed. A call of a let's name keeps each argument it writes: the
            // let would supply its own value otherwise.
            if (!includes(authored_seeds, key) && !includes(keep_keys, key)
                && repeats_default(formatted, spec, default_spec, options))
                continue;
            parts.push_back(key + u": " + text(formatted));
        }
    Value args = jsv::get(call, u"args");
    if (jsv::truthy(args) && jsv::to_number(field(args, u"length")) > 0) {
        std::size_t index = 0;
        for (const auto& arg : jsv::iterate(args, u"call.args"))
            parts.push_back(text(format_argument(arg, slot_spec(slots, true, index++, JsString()))));
    }
    bool has_kwargs = kwarg_count > 0 && !parts.empty();
    JsString op = text(name);
    if (multiline && has_kwargs && parts.size() > 2) {
        for (JsString& part : parts) part = child_indent + part;
        return op + u"(\n" + join_text(parts, u",\n") + u"\n" + parent_indent + u")";
    }
    return op + u"(" + join_text(parts, u", ") + u")";
}
JsString unparse_chain(const Value& chain, const UnparseOptions& options) {
    if (chain.is_null() || chain.is_undefined()) throw jsv::cannot_read(chain, u"map");
    if (!chain.is_array()) throw jsv::not_a_function(u"chain.map");
    std::vector<JsString> parts;
    UnparseOptions call_options = options;
    for (const Value& call : chain.as_array()) {
        call_options.indent = Value(parts.empty() ? 0 : 2);
        const JsString code = unparse_call(call, call_options);
        const Value ns = override_namespace(call);
        parts.push_back(jsv::truthy(ns) ? u"from(" + text(ns) + u", " + code + u")" : code);
    }
    return join_text(parts, u"\n  .");
}
namespace {
Value numeric_node(const Value& node) { return is(node, u"Number") ? field(node, u"value") : Value(); }
JsString quoted_decoded(const Value& raw) {
    if (!raw.is_string()) throw JsError(u"TypeError", u"decodeJsonStringLiteralContent requires a string");
    return jsv::quote_json_utf16(decodeJsonStringLiteralContent(raw.as_string()));
}
Value last_segment(const Value& path) {
    double index = jsv::to_number(jsv::get(path, u"length")) - 1;
    return jsv::get_v(path, Value(index));
}
void push_if_non_default(std::vector<JsString>& parts, const char16_t* name, const Value& node, double def,
                         const UnparseOptions& options, bool has_default = true) {
    if (!jsv::truthy(node)) return;
    if (has_default && jsv::strict_equals(numeric_node(node), Value(def))) return;
    parts.push_back(JsString(name) + u": " + text(format_let_expr(node, options)));
}
Value format_let_oscillator(const Value& expr, const UnparseOptions& options) {
    Value kind = field(expr, u"oscType");
    JsString type = u"sine";
    static const Enums standard;
    if (is(kind, u"Member") && jsv::truthy(field(kind, u"path"))) {
        // A member written in its typed slot keeps the short name the slot
        // gives it; otherwise keep the path as written.
        const Object std_enums = standard.std().raw().as_object();
        const Value bare = enum_paths::bare_member_name(kind, Value(u"oscKind"), Value(), std_enums, std_enums);
        Value path = field(kind, u"path");
        if (!bare.is_undefined()) type = text(bare);
        else if (path.is_array()) type = jsv::join(path.as_array(), u".");
        else throw jsv::not_a_function(u"expr.path.join");
    } else if (is(kind, u"Ident"))
        type = text(field(kind, u"name"));
    else if (is(kind, u"Number")) {
        Value n = field(kind, u"value");
        static const char16_t* names[] = {u"sine", u"tri", u"saw", u"sawInv", u"square", u"noise1d", u"noise2d"};
        constexpr double count = std::size(names);
        if (n.is_number() && n.as_number() >= 0 && n.as_number() < count && std::floor(n.as_number()) == n.as_number())
            type = JsString(names[static_cast<int>(n.as_number())]);
        else
            type = text(format_let_expr(kind, options));
    } else if (jsv::truthy(kind))
        type = text(format_let_expr(kind, options));
    std::vector<JsString> parts{u"type: " + type};
    for (const auto& [key, def] : std::initializer_list<std::pair<const char16_t*, double>>{
             {u"min", 0}, {u"max", 1}, {u"speed", 1}, {u"offset", 0}, {u"seed", 1}})
        push_if_non_default(parts, key, field(expr, key), def, options);
    return Value(u"osc(" + join_text(parts, u", ") + u")");
}
Value format_let_midi(const Value& expr, const UnparseOptions& options) {
    static const char16_t* names[] = {u"noteChange", u"gateNote", u"gateVelocity", u"triggerNote",
                                      u"velocity",   u"cc",       u"cc14",         u"nrpn",
                                      u"pitchBend",  u"pressure", u"polyPressure"};
    std::vector<JsString> parts;
    Value channel = field(expr, u"channel");
    if (jsv::truthy(channel)) parts.push_back(u"channel: " + text(format_let_expr(channel, options)));
    Value mode = field(expr, u"mode");
    JsString mode_text;
    if (is(mode, u"Member") && jsv::truthy(field(mode, u"path"))) {
        JsString n = text(last_segment(field(mode, u"path")));
        if (n != u"velocity") mode_text = n;
    } else if (is(mode, u"Ident")) {
        const JsString n = text(field(mode, u"name"));
        if (n != u"velocity") mode_text = n;
    }
    else if (is(mode, u"Number")) {
        // A value the program took from a variable keeps the variable's name.
        if (jsv::truthy(field(mode, u"_varRef"))) mode_text = text(field(mode, u"_varRef"));
        else if (!jsv::strict_equals(field(mode, u"value"), 4)) mode_text = text(field(mode, u"value"));
    } else if (mode.is_number()) {
        if (!jsv::strict_equals(mode, 4)) mode_text = text(mode);
    } else if (jsv::truthy(mode))
        mode_text = text(format_let_expr(mode, options));
    if (!mode_text.empty()) parts.push_back(u"mode: " + mode_text);
    for (const auto& [key, def] :
         std::initializer_list<std::pair<const char16_t*, double>>{{u"min", 0}, {u"max", 1}, {u"sensitivity", 1}})
        push_if_non_default(parts, key, field(expr, key), def, options);
    for (const char16_t* key : {u"cc", u"nrpn"})
        push_if_non_default(parts, key, field(expr, key), 0, options, false);
    if (jsv::truthy(field(expr, u"zone"))) {
        Object zone_spec;
        zone_spec.set(u"enum", Value(u"midiZone"));
        parts.push_back(u"zone: " + text(format_let_expr(field(expr, u"zone"), options, Value(zone_spec))));
    }
    push_if_non_default(parts, u"members", field(expr, u"members"), 0, options, false);
    for (const char16_t* key : {u"name", u"id"}) {
        Value n = field(expr, key);
        if (is(n, u"String")) parts.push_back(JsString(key) + u": " + quoted_decoded(field(n, u"value")));
    }
    return Value(u"midi(" + join_text(parts, u", ") + u")");
}
Value format_let_audio(const Value& expr, const UnparseOptions& options) {
    Value band = field(expr, u"band");
    Object band_spec;
    band_spec.set(u"enum", Value(u"audioBand"));
    std::vector<JsString> parts{u"band: " + (jsv::truthy(band)
                                                 ? (is(band, u"String") ? quoted_decoded(field(band, u"value"))
                                                                        : text(format_let_expr(band, options, Value(band_spec))))
                                                 : JsString(u"low"))};
    for (const auto& [key, def] :
         std::initializer_list<std::pair<const char16_t*, double>>{{u"min", 0}, {u"max", 1}, {u"channel", 0}}) {
        Value node = field(expr, key);
        if (!jsv::truthy(node)) continue;
        if (JsString(key) != u"channel" && jsv::strict_equals(numeric_node(node), Value(def))) continue;
        parts.push_back(
            JsString(key) + u": " +
            (is(node, u"String") ? quoted_decoded(field(node, u"value")) : text(format_let_expr(node, options))));
    }
    for (const char16_t* key : {u"name", u"id"}) {
        Value n = field(expr, key);
        if (is(n, u"String")) parts.push_back(JsString(key) + u": " + quoted_decoded(field(n, u"value")));
    }
    return Value(u"audio(" + join_text(parts, u", ") + u")");
}

JsString format_expressions(const Value& nodes, const UnparseOptions& options) {
    std::vector<JsString> parts;
    if (nodes.is_array())
        for (const Value& node : nodes.as_array()) parts.push_back(text(format_let_expr(node, options)));
    return join_text(parts, u", ");
}
// A side of an operator. A lower-precedence operand is parenthesized, and a
// right operand of equal precedence, which the parser would otherwise regroup
// to the left.
JsString format_operand(const Value& node, const Value& outer_op, bool right, const UnparseOptions& options) {
    const JsString code = text(format_let_expr(node, options));
    if (!is(node, u"Binary") || jsv::truthy(field(node, u"_varRef"))) return code;
    const auto precedence = [](const Value& op) {
        return jsv::strict_equals(op, Value(u"*")) || jsv::strict_equals(op, Value(u"/")) ? 2 : 1;
    };
    const int inner = precedence(field(node, u"op")), outer = precedence(outer_op);
    return inner < outer || (right && inner == outer) ? u"(" + code + u")" : code;
}
}
Value format_let_expr(const Value& expr, const UnparseOptions& options, const Value& spec) {
    DepthGuard guard;
    if (!jsv::truthy(expr)) return Value(u"null");
    Value var = field(expr, u"_varRef");
    if (jsv::truthy(var)) return var;
    Value type = field(expr, u"type");
    if (!type.is_string()) return format_value(expr, Value::null(), options);
    const auto& t = type.as_string();
    if (t == u"Random") {
        // A pick carries the type of its destination; its other arguments are
        // independent expressions.
        const bool pick = jsv::strict_equals(field(expr, u"fn"), u"pick");
        JsString parts;
        // The array copy keeps its elements alive while they format.
        const Array arguments = field(expr, u"args").is_array() ? field(expr, u"args").as_array() : Array{};
        for (const Value& arg : arguments) {
            const JsString written = pick ? text(format_let_expr(arg, options, spec))
                                         : text(format_let_expr(arg, options));
                if (!parts.empty()) parts += u", ";
                parts += written;
            }
        for (const auto& [key, value] : jsv::entries(field(expr, u"kwargs")))
            parts += (parts.empty() ? u"" : u", ") + key + u": " + text(format_let_expr(value, options));
        return Value(text(field(expr, u"fn")) + u"(" + parts + u")");
    }
    if (t == u"Binary") {
        const Value op = field(expr, u"op");
        return Value(format_operand(field(expr, u"left"), op, false, options) + u" " + text(op) + u" "
                     + format_operand(field(expr, u"right"), op, true, options));
    }
    if (t == u"Unary") {
        const Value arg = field(expr, u"arg");
        const JsString code = text(format_let_expr(arg, options));
        return Value(is(arg, u"Binary") && !jsv::truthy(field(arg, u"_varRef")) ? u"-(" + code + u")" : u"-" + code);
    }
    if (t == u"Color" && field(expr, u"value").is_array()) return Value(format_color_literal(field(expr, u"value")));
    if (t == u"ArrayLiteral") return Value(u"[" + format_expressions(field(expr, u"elements"), options) + u"]");
    if (t == u"Number") return Value(format_lossless_value(field(expr, u"value")));
    if (t == u"String") {
        Value raw = field(expr, u"value");
        if (raw.is_null() || raw.is_undefined()) throw jsv::cannot_read(raw, u"includes");
        if (!raw.is_string()) throw jsv::not_a_function(u"value.includes");
        return Value(format_string_literal(raw.as_string()));
    }
    if (t == u"Boolean") return Value(jsv::truthy(field(expr, u"value")) ? u"true" : u"false");
    if (t == u"Ident") return field(expr, u"name");
    if (t == u"Member") {
        Value path = field(expr, u"path");
        if (path.is_null() || path.is_undefined()) throw jsv::cannot_read(path, u"join");
        if (!path.is_array()) throw jsv::not_a_function(u"expr.path.join");
        Value slot_enum = field(spec, u"enum");
        if (!jsv::truthy(slot_enum)) slot_enum = field(spec, u"enumPath");
        // A descriptor's typed slot is given by the standard enums, which are
        // present whether or not the caller supplied a table.
        static const Enums standard;
        const Object enums = jsv::is_object_like(options.enums)
            ? Object(options.enums.as_object())
            : Object(standard.std().raw().as_object());
        const Value bare = enum_paths::bare_member_name(expr, slot_enum, field(spec, u"choices"), enums, enums);
        if (!bare.is_undefined()) return Value(jsv::to_string(bare));
        return Value(jsv::join(path.as_array(), u"."));
    }
    if (t == u"Oscillator") return format_let_oscillator(expr, options);
    if (t == u"Midi") return format_let_midi(expr, options);
    if (t == u"Audio") return format_let_audio(expr, options);
    if (t == u"Call") {
        // A vector constructor with a bound component is a value, not an
        // effect call: its osc(), midi() and audio() arguments are parser
        // nodes, which unparse_call would format as compiled values.
        const Value name = field(expr, u"name"), args = field(expr, u"args");
        const bool vector = jsv::strict_equals(name, u"vec2") || jsv::strict_equals(name, u"vec3")
            || jsv::strict_equals(name, u"vec4");
        if (vector && !jsv::truthy(field(expr, u"kwargs")) && args.is_array()
            && std::any_of(args.as_array().begin(), args.as_array().end(), [](const Value& arg) {
                   return is(arg, u"Oscillator") || is(arg, u"Midi") || is(arg, u"Audio");
               }))
            return Value(text(name) + u"(" + format_expressions(args, options) + u")");
        JsString code;
        if (has_ast_expression(expr) && !options.let_arguments) {
            UnparseOptions expression_options = options;
            expression_options.let_arguments = true;
            code = unparse_call(expr, expression_options);
        } else {
            code = unparse_call(expr, options);
        }
        const Value ns = override_namespace(expr);
        return Value(jsv::truthy(ns) ? u"from(" + text(ns) + u", " + code + u")" : code);
    }
    if (t == u"Chain") return Value(unparse_chain(field(expr, u"chain"), options));
    if (t == u"Func")
        // The parser keeps the arrow-function body as source text.
        return Value(u"() => " + text(field(expr, u"src")));
    return format_value(expr, Value::null(), options);
}
namespace {
struct ChainElement {
    JsString code;
    Value comments;
    bool sub_begin = false, sub_end = false;
};
struct StepEntry {
    Value temp, step, override;
};
const StepEntry* lookup_step(const std::vector<StepEntry>& entries, const Value& key) {
    for (const auto& entry : entries)
        if (jsv::same_value_zero(entry.temp, key)) return &entry;
    return nullptr;
}
void collect_dependencies(const std::vector<StepEntry>& entries, const Value& index, Array& collected) {
    Array pending{index};
    auto has = [&](const Value& key) {
        return std::any_of(collected.begin(), collected.end(),
                           [&](const Value& v) { return jsv::same_value_zero(v, key); });
    };
    while (!pending.empty()) {
        Value key = pending.back();
        pending.pop_back();
        if (has(key)) continue;
        const StepEntry* entry = lookup_step(entries, key);
        if (!entry) continue;
        collected.push_back(key);
        Array next;
        Value from = field(entry->step, u"from");
        if (!from.is_null() && !from.is_undefined()) next.push_back(from);
        Object merged;
        jsv::spread_into(merged, field(entry->step, u"args"));
        jsv::spread_into(merged, entry->override);
        for (const auto& arg_key : merged.keys()) {
            Value val = *merged.find(arg_key);
            if (jsv::strict_equals(field(val, u"kind"), Value(u"temp"))) next.push_back(field(val, u"index"));
        }
        for (auto it = next.rbegin(); it != next.rend(); ++it) pending.push_back(*it);
    }
}
JsString join_chain(const std::vector<ChainElement>& chain) {
    std::vector<JsString> parts;
    bool in_sub = false;
    for (size_t i = 0; i < chain.size(); ++i) {
        const auto& e = chain[i];
        if (e.comments.is_array())
            for (const auto& comment : e.comments.as_array())
                parts.push_back((i == 0 ? JsString() : in_sub ? JsString(u"    ") : JsString(u"  ")) + text(comment));
        if (e.sub_begin) {
            parts.push_back((i == 0 ? JsString() : JsString(u"  .")) + e.code);
            in_sub = true;
            continue;
        }
        if (e.sub_end) {
            parts.push_back(u"  " + e.code);
            in_sub = false;
            continue;
        }
        parts.push_back((i == 0 ? JsString() : in_sub ? JsString(u"    .") : JsString(u"  .")) + e.code);
    }
    return join_text(parts, u"\n");
}
Value name_or_self(const Value& v) { return fallback(field(v, u"name"), v); }
Value override_at(const Value& overrides, size_t index) {
    return field(overrides, utf8_to_js(std::to_string(index)));
}
bool nullish(const Value& v) { return v.is_null() || v.is_undefined(); }
const Array& items_of(const Value& v) {
    static const Array empty;
    return v.is_array() ? v.as_array() : empty;
}
Array items_of(Value&& v) { return v.is_array() ? std::move(v.as_array()) : Array{}; }
bool includes(const Value& list, const JsString& key) {
    const Array& items = items_of(list);
    return std::any_of(items.begin(), items.end(), [&](const Value& item) { return jsv::strict_equals(item, Value(key)); });
}
void push_comments(std::vector<JsString>& lines, const Value& comments) {
    for (const Value& comment : items_of(comments)) lines.push_back(nullish(comment) ? JsString() : text(comment));
}

// The op schema the validator fills default values from, keyed by parameter,
// for a step without an effect definition.
Value specs_for(const OpSpec* op) {
    Object result;
    if (!op) return Value(result);
    for (const auto& arg : op->args) {
        Object spec;
        spec.set(u"name", arg.name);
        spec.set(u"type", arg.type);
        if (arg.hasDefault()) spec.set(u"default", arg.defaultValue.raw());
        if (arg.hasEnumPath()) spec.set(u"enum", arg.enumPath.raw());
        if (arg.hasChoices()) spec.set(u"choices", arg.choicesValue.raw());
        result.set(arg.name, Value(spec));
    }
    return Value(result);
}
Value effect_definition(const Value& step, const UnparseOptions& options) {
    if (!options.get_effect_def) return Value::null();
    const Value ns = field(step, u"namespace");
    return options.get_effect_def(field(step, u"op"),
                                  fallback(field(ns, u"namespace"), fallback(field(ns, u"resolved"), Value::null())));
}
// A size a consumer inherits from its producer, which the runtime ignores.
bool is_inherited_size(const Value& specs, const JsString& key) {
    return (key == u"volumeSize" || key == u"stateSize")
        && jsv::strict_equals(field(field(own(specs, key), u"ui"), u"control"), Value(false));
}
bool same_text(const Value& a, const Value& b) { return jsv::strict_equals(format_value(a), format_value(b)); }

// Whether a compiled program draws: the validator saw a random call, a maybe
// decision or an inherited seed, or the program has a seed directive.
bool program_draws(const Value& compiled) {
    // The validator's record, and a seed directive a host set afterwards.
    return jsv::strict_equals(field(compiled, u"draws"), Value(true)) || !field(compiled, u"seed").is_undefined();
}

// A statement or chain the unparser writes from its parser node.
bool has_structure(const Value& node) {
    if (is(node, u"MaybeStmt")) return true;
    const Value chain = field(node, u"chain");
    const Array& links = items_of(chain);
    return std::any_of(links.begin(), links.end(),
                       [](const Value& link) { return is(link, u"Use") || is(link, u"MaybeTail"); });
}

// Writes a statement from its parser node. Statements with a part, a use or a
// maybe are written this way, so the source keeps them and never their
// expansion.
class SourceWriter {
public:
    explicit SourceWriter(const UnparseOptions& options) : options_(options) {}

    JsString statement(const Value& node, const JsString& indent = JsString()) const {
        DepthGuard guard;
        JsString out;
        const Value comments = field(node, u"leadingComments");
        for (const Value& comment : items_of(comments)) out += indent + text(comment) + u"\n";
        const JsString type = text(field(node, u"type"));
        const JsString close = u"\n" + indent + u"}";
        if (type == u"PartDecl") {
            return out + indent + u"part " + text(field(node, u"name")) + u" {\n" + block(field(node, u"body"), indent) + close;
        }
        if (type == u"MaybeStmt") {
            return out + indent + u"maybe(" + expression(field(node, u"probability"), indent) + u") {\n"
                + block(field(node, u"body"), indent) + close;
        }
        if (type == u"IfStmt") {
            out += indent + u"if (" + expression(field(node, u"condition"), indent) + u") {\n"
                + block(field(node, u"then"), indent) + close;
            const Value elif = field(node, u"elif");
            for (const Value& branch : items_of(elif)) {
                out += u" elif (" + expression(field(branch, u"condition"), indent) + u") {\n"
                    + block(field(branch, u"then"), indent) + close;
            }
            const Value otherwise = field(node, u"else");
            if (jsv::truthy(otherwise)) out += u" else {\n" + block(otherwise, indent) + close;
            return out;
        }
        if (type == u"VarAssign") {
            return out + indent + u"let " + text(field(node, u"name")) + u" = " + expression(field(node, u"expr"), indent);
        }
        const Value chain = field(node, u"chain");
        const Array& links = items_of(chain);
        if (type == u"ChainTail") return out + tail(links, 0, indent);
        if (links.empty()) throw jsv::cannot_read(Value(), u"type");
        out += indent + element(links.front(), indent);
        return links.size() > 1 ? out + u"\n" + tail(links, 1, indent + u"  ") : out;
    }

private:
    const UnparseOptions& options_;

    static JsString wrap_from(const Value& call, const JsString& code) {
        const Value ns = override_namespace(call);
        return jsv::truthy(ns) ? u"from(" + text(ns) + u", " + code + u")" : code;
    }
    JsString block(const Value& body, const JsString& indent) const {
        std::vector<JsString> lines;
        for (const Value& item : items_of(body)) lines.push_back(statement(item, indent + u"    "));
        return join_text(lines, u"\n");
    }
    // A value is a parser node. An effect or chain passed as a value is
    // written here, as authored; unparse_call() formats compiled values.
    JsString expression(const Value& value, const JsString& indent) const {
        if (is(value, kRawDsl)) return text(field(value, u"text"));
        if (!jsv::truthy(field(value, u"_varRef"))) {
            if (is(value, u"Call")) {
                return wrap_from(value, call(field(value, u"name"), field(value, u"args"), field(value, u"kwargs"), indent));
            }
            if (is(value, u"Chain")) {
                std::vector<JsString> links;
                const Value chain = field(value, u"chain");
                for (const Value& link : items_of(chain)) links.push_back(element(link, indent));
                return join_text(links, u".");
            }
        }
        return text(format_let_expr(value, options_));
    }
    JsString call(const Value& name, const Value& args, const Value& kwargs, const JsString& indent) const {
        std::vector<JsString> parts;
        for (const Value& arg : items_of(args)) parts.push_back(expression(arg, indent));
        for (const auto& [key, value] : jsv::entries(kwargs)) parts.push_back(key + u": " + expression(value, indent));
        return text(name) + u"(" + join_text(parts, u", ") + u")";
    }
    JsString id_part(const Value& node, const JsString& indent) const {
        const Value written = field(node, u"_id");
        if (written.is_undefined()) return JsString();
        const Value id = element_id_value(written);
        return u"_id: " + (id.is_string() ? format_string_literal(id.as_string()) : expression(written, indent));
    }
    // A reference's name, or the text of the node that chooses it.
    JsString reference(const Value& node, const JsString& indent, bool written = false) const {
        const Value name = field(node, u"name");
        if (!nullish(name)) return text(name);
        return written ? text(node) : expression(node, indent);
    }
    JsString element(const Value& node, const JsString& line_indent) const {
        const JsString type = text(field(node, u"type"));
        const bool skipped = jsv::strict_equals(field(node, u"_skip"), Value(true));
        if (type == u"Use") return call(Value(u"use"), Value(Array{field(node, u"target")}), field(node, u"kwargs"), line_indent);
        if (type == u"Write" || type == u"Write3D") {
            const JsString id = id_part(node, line_indent);
            const JsString target = type == u"Write"
                ? u"write(" + reference(field(node, u"surface"), line_indent, true)
                : u"write3d(" + reference(field(node, u"tex3d"), line_indent, true) + u", "
                    + reference(field(node, u"geo"), line_indent, true);
            return target + (id.empty() ? JsString() : u", " + id) + u")";
        }
        if (type == u"Read" || type == u"Read3D") {
            // Positional form with neither _skip nor _id, keyword form with
            // either, so a call never mixes the two forms.
            const bool volume = type == u"Read3D";
            const Value geo = volume ? field(node, u"geo") : Value();
            std::vector<std::pair<JsString, JsString>> fields{
                {volume ? u"tex3d: " : u"surface: ",
                 reference(field(node, volume ? u"tex3d" : u"surface"), line_indent)}};
            if (jsv::truthy(geo)) fields.emplace_back(u"geo: ", reference(geo, line_indent));
            const JsString id = id_part(node, line_indent);
            const bool keywords = !id.empty() || skipped;
            std::vector<JsString> parts;
            if (!id.empty()) parts.push_back(id);
            for (const auto& [keyword, value] : fields) parts.push_back(keywords ? keyword + value : value);
            if (skipped) parts.push_back(u"_skip: true");
            return (volume ? u"read3d(" : u"read(") + join_text(parts, u", ") + u")";
        }
        if (type == u"MaybeTail") {
            const Value body = field(node, u"body");
            return u"maybe(" + expression(field(node, u"probability"), line_indent) + u") {\n"
                + tail(items_of(body), 0, line_indent + u"    ") + u"\n" + line_indent + u"}";
        }
        if (type == u"Subchain") {
            std::vector<JsString> meta, body;
            for (const char16_t* key : {u"name", u"id"}) {
                const Value value = field(node, key);
                if (jsv::truthy(value)) meta.push_back(JsString(key) + u": " + format_string_literal(text(value)));
            }
            const Value links = field(node, u"body");
            for (const Value& link : items_of(links)) {
                body.push_back(line_indent + u"    ." + element(link, line_indent + u"    "));
            }
            return u"subchain(" + join_text(meta, u", ") + u") {\n" + join_text(body, u"\n") + u"\n" + line_indent + u"}";
        }
        if (options_.source_call_edits) {
            if (const auto identity = nodeIdentity(node)) {
                const auto edit = options_.source_call_edits->find(*identity);
                if (edit != options_.source_call_edits->end()) {
                    return wrap_from(node, call(field(node, u"name"), edit->second.args, edit->second.kwargs, line_indent));
                }
            }
        }
        return wrap_from(node, call(field(node, u"name"), field(node, u"args"), field(node, u"kwargs"), line_indent));
    }
    // A chain fragment that continues another chain: one element per line.
    JsString tail(const Array& links, size_t first, const JsString& line_indent) const {
        std::vector<JsString> lines;
        for (size_t i = first; i < links.size(); ++i) {
            const Value comments = field(links[i], u"leadingComments");
            for (const Value& comment : items_of(comments)) lines.push_back(line_indent + text(comment));
            lines.push_back(line_indent + (is(links[i], u"MaybeTail") ? u"" : u".") + element(links[i], line_indent));
        }
        return join_text(lines, u"\n");
    }
};

struct SourceCallStep {
    Value step;
    std::optional<size_t> index;
    bool structured = false;
};

// The keywords and positionals a structured statement's call is written with
// after its step's edits: the host's overrides, values changed in place, and
// pinned seeds. No entry when nothing changed.
std::optional<SourceCallEdit> source_call_edit(const SourceCallStep& entry, const Value& overrides,
                                               const UnparseOptions& options, const EffectRegistry& registry) {
    const Value& step = entry.step;
    const Value source_call = field(step, u"sourceCall");
    const Value source_kwargs = field(source_call, u"kwargs");
    const Value args = field(step, u"args");
    const Value effect_def = effect_definition(step, options);
    const Value specs = fallback(field(effect_def, u"globals"), Value(Object{}));
    const OpSpec* op = registry.getOp(JsText(text(field(step, u"op"))));
    const Value schema = jsv::truthy(effect_def) ? Value(Object{}) : specs_for(op);
    const auto definition = [&](const JsString& key) {
        const Value spec = own(specs, key);
        return nullish(spec) ? own(schema, key) : spec;
    };
    const auto surface_name = [](const Value& v) {
        const Value kind = v.is_object() ? field(v, u"kind") : Value();
        return jsv::truthy(kind) && !jsv::strict_equals(kind, Value(u"temp")) ? field(v, u"name") : v;
    };
    std::vector<std::pair<JsString, Value>> changed;
    const auto find_change = [&](const JsString& key) {
        return std::find_if(changed.begin(), changed.end(), [&](const auto& item) { return item.first == key; });
    };
    const auto change = [&](const JsString& key, const Value& value) {
        const auto found = find_change(key);
        if (found == changed.end()) changed.emplace_back(key, value);
        else found->second = value;
    };

    // In-place host edits and deletions on a call of a let's name.
    const Value compiled_args = field(step, u"letCallArgs");
    const bool let_skips = jsv::truthy(field(step, u"letSkips"));
    if (jsv::truthy(field(step, u"letCall")) && compiled_args.is_object()) {
        for (const auto& [key, compiled_key] : jsv::entries(compiled_args)) {
            if (!has_own(args, key)) {
                if (key == u"_skip") {
                    if (let_skips) change(key, Value(false));
                } else if (const Value def = field(definition(key), u"default"); !def.is_undefined()) {
                    change(key, def);
                }
            } else if (!jsv::strict_equals(Value(argValueKey(own(args, key))), compiled_key)) {
                change(key, surface_name(own(args, key)));
            }
        }
    }

    const Value step_overrides = entry.index ? fallback(override_at(overrides, *entry.index), Value(Object{})) : Value(Object{});
    for (const auto& [key, raw] : jsv::entries(step_overrides)) {
        if (key == u"from" || key == u"temp") continue;
        const bool meta = !key.empty() && key[0] == u'_';
        if (meta && key != u"_skip" && key != u"_id") continue;
        if (is_inherited_size(specs, key)) continue;
        if (!meta && jsv::truthy(effect_def) && own(specs, key).is_undefined()) continue;
        const Value arg = own(args, key);
        if (jsv::strict_equals(field(arg, u"kind"), Value(u"temp"))) continue;
        const Value before = surface_name(arg);
        const Value after = surface_name(raw);
        if (key == u"_skip") {
            const bool skip = jsv::strict_equals(after, Value(true));
            if (jsv::strict_equals(before, Value(true)) != skip) change(key, Value(skip));
            continue;
        }
        const Value var = after.is_object() ? field(after, u"_varRef") : Value();
        if (jsv::truthy(var)) {
            if (jsv::strict_equals(field(before, u"_varRef"), var)) continue;
            const Value written = own(source_kwargs, key);
            if (is(written, u"Ident") && jsv::strict_equals(field(written, u"name"), var)) continue;
        }
        if (!same_text(after, before)) change(key, after);
    }

    const Value pinned = field(step, u"pinnedSeeds");
    for (const Value& item : items_of(pinned)) {
        const JsString key = text(item);
        if (find_change(key) == changed.end() && own(source_kwargs, key).is_undefined() && !own(args, key).is_undefined()) {
            change(key, own(args, key));
        }
    }
    if (changed.empty()) return std::nullopt;

    Array next_args = items_of(field(source_call, u"args"));
    Object next_kwargs;
    jsv::spread_into(next_kwargs, source_kwargs);
    const auto raw_dsl = [](const JsString& code) {
        Object node;
        node.set(u"type", Value(kRawDsl));
        node.set(u"text", Value(code));
        return Value(std::move(node));
    };

    // A positional that gives an edited key becomes a keyword with the others,
    // so no key is bound twice.
    if (!next_args.empty()) {
        const Value positional_params = field(step, u"sourcePositionalParams");
        const auto names_at = [&](size_t index) {
            std::vector<JsString> names;
            for (const Value& entry_at : items_of(positional_params)) {
                if (!jsv::strict_equals(jsv::get(entry_at, u"0"), Value(static_cast<double>(index)))) continue;
                for (const Value& name : items_of(jsv::get(entry_at, u"1"))) names.push_back(text(name));
            }
            if (names.empty() && op && index < op->args.size()) names.push_back(op->args[index].name);
            return names;
        };
        const auto is_changed = [&](const JsString& name) { return find_change(name) != changed.end(); };
        bool collides = false;
        if (positional_params.is_array()) {
            for (const Value& entry_at : positional_params.as_array()) {
                for (const Value& name : items_of(jsv::get(entry_at, u"1"))) collides = collides || is_changed(text(name));
            }
        } else {
            for (size_t i = 0; op && i < next_args.size() && i < op->args.size(); ++i) {
                collides = collides || is_changed(op->args[i].name);
            }
        }
        if (collides) {
            for (size_t i = 0; i < next_args.size(); ++i) {
                const std::vector<JsString> names = names_at(i);
                for (const JsString& name : names) {
                    if (next_kwargs.has(name)) continue;
                    if (names.size() == 1) {
                        next_kwargs.set(name, next_args[i]);
                    } else if (!is_changed(name) && !own(args, name).is_undefined()) {
                        next_kwargs.set(name, raw_dsl(text(format_value(own(args, name), fallback(own(specs, name), Value::null()),
                                                                        options, own(field(step, u"argSources"), name)))));
                    }
                }
            }
            next_args.clear();
        }
    }

    for (const auto& [key, value] : changed) {
        if (key == u"_skip") {
            if (jsv::strict_equals(value, Value(true))) next_kwargs.set(key, raw_dsl(u"true"));
            else if (let_skips) next_kwargs.set(key, raw_dsl(u"false"));
            else next_kwargs.erase(key);
            continue;
        }
        if (key == u"_id") {
            if (nullish(value)) next_kwargs.erase(key);
            else next_kwargs.set(key, raw_dsl(format_string_literal(text(value))));
            continue;
        }
        const Value spec = fallback(own(specs, key), Value::null());
        const Value default_spec = jsv::truthy(spec) ? spec : own(schema, key);
        const Value formatted = format_value(value, spec, options, own(field(step, u"argSources"), key));
        const bool keep = jsv::truthy(field(step, u"letCall")) || includes(field(step, u"authoredSeeds"), key)
            || includes(pinned, key) || jsv::truthy(own(field(step, u"inheritedSeeds"), key));
        if (!keep && repeats_default(formatted, spec, default_spec, options)) {
            next_kwargs.erase(key);
            continue;
        }
        next_kwargs.set(key, raw_dsl(text(formatted)));
    }
    return SourceCallEdit{Value(std::move(next_args)), Value(std::move(next_kwargs))};
}

// Collect the edits of calls written by SourceWriter: those of structured
// chains, and of part bodies with one use. The body of a part with several
// uses is never changed from one step's overrides.
std::map<size_t, SourceCallEdit> source_call_edits(const Value& compiled, const Value& overrides,
                                                    const UnparseOptions& options, const EffectRegistry& registry) {
    std::map<size_t, std::vector<SourceCallStep>> steps_by_call;
    const auto record = [&](const Value& step, std::optional<size_t> index, bool structured) {
        if (const auto identity = nodeIdentity(field(step, u"sourceCall"))) {
            steps_by_call[*identity].push_back({step, index, structured});
        }
    };
    std::function<void(const Value&)> visit_branches = [&](const Value& plan) {
        const auto visit = [&](const Value& body) {
            for (const Value& sub : items_of(body)) {
                const Value chain = field(sub, u"chain");
                if (chain.is_array()) {
                    for (const Value& step : chain.as_array()) record(step, std::nullopt, true);
                } else if (sub.is_object()) {
                    visit_branches(sub);
                }
            }
        };
        visit(field(plan, u"then"));
        const Value elif = field(plan, u"elif");
        for (const Value& branch : items_of(elif)) visit(field(branch, u"then"));
        visit(field(plan, u"else"));
    };
    size_t index = 0;
    const Value plans = field(compiled, u"plans");
    for (const Value& plan : items_of(plans)) {
        const Value chain = field(plan, u"chain");
        if (chain.is_array()) {
            const bool structured = has_structure(field(plan, u"source"));
            for (const Value& step : chain.as_array()) record(step, index++, structured);
        } else if (plan.is_object()) {
            visit_branches(plan);
        }
    }
    std::map<size_t, SourceCallEdit> edits;
    for (const auto& [identity, entries] : steps_by_call) {
        if (entries.size() != 1) continue;
        const std::optional<JsString> part = seeding::owningPart(compiled, identity);
        if (!entries.front().structured && !part) continue;
        if (part && seeding::partInstanceCount(compiled, *part) > 1) continue;
        if (auto edit = source_call_edit(entries.front(), overrides, options, registry)) edits.emplace(identity, std::move(*edit));
    }
    return edits;
}

// Unparse a compiled control-flow plan (Branch, Break, Continue or
// Return), or a `let` (VarAssign) inside a block body. Conditions and
// return values come from the parser statement that the validator keeps
// as `plan.source`. Block bodies are unparsed as programs; their lines
// are not indented, so string literals in them keep their content. An
// empty result stands for the reference null (an unknown plan type).
JsString unparse_control_flow(const Value& plan, const Value& search, const UnparseOptions& options,
                              const EffectRegistry& registry) {
    const Value source = field(plan, u"source");
    // `body` is the parser block, which keeps the comments before its '}'
    auto block = [&](const Value& plans, const Value& trailing) -> JsString {
        Object nested;
        nested.set(u"searchNamespaces", search);
        nested.set(u"plans", jsv::truthy(plans) ? plans : Value(Array{}));
        nested.set(u"trailingComments", jsv::truthy(trailing) ? trailing : Value(Array{}));
        UnparseOptions nested_options = options;
        nested_options.omit_search_directive = Value(true);
        Value code(unparse(Value(nested), Value(Object{}), nested_options, registry));
        return code.as_string().empty() ? JsString() : code.as_string() + u"\n";
    };
    const JsString t = text(field(plan, u"type"));
    JsString body;
    if (t == u"Branch") {
        auto condition = [&](const Value& node) -> Value {
            return jsv::truthy(node) ? format_let_expr(node, options)
                                     : format_value(field(plan, u"cond"), Value::null(), options);
        };
        body = u"if (" + text(condition(field(source, u"condition"))) + u") {\n" +
               block(fallback(field(plan, u"then"), Value(Array{})), field(source, u"_thenTrailingComments")) + u"}";
        Value elif = fallback(field(plan, u"elif"), Value(Array{}));
        const size_t elif_count = elif.is_array() ? elif.as_array().size() : 0;
        Value elif_source = field(source, u"elif");
        for (size_t index = 0; index < elif_count; ++index) {
            const Value& entry = elif.as_array()[index];
            Value elif_condition;
            Value trailing;
            if (elif_source.is_array() && index < elif_source.as_array().size()) {
                const Value& es = elif_source.as_array()[index];
                if (jsv::truthy(es)) {
                    elif_condition = format_let_expr(field(es, u"condition"), options);
                    trailing = field(es, u"_trailingComments");
                }
            }
            if (!jsv::truthy(elif_condition))
                elif_condition = format_value(field(entry, u"cond"), Value::null(), options);
            body += u" elif (" + text(elif_condition) + u") {\n" +
                    block(fallback(field(entry, u"then"), Value(Array{})), trailing) + u"}";
        }
        bool emit_else;
        if (jsv::truthy(source)) emit_else = jsv::truthy(field(source, u"else"));
        else {
            Value else_plans = field(plan, u"else");
            emit_else = else_plans.is_array() && !else_plans.as_array().empty();
        }
        if (emit_else)
            body += u" else {\n" + block(fallback(field(plan, u"else"), Value(Array{})),
                                         field(source, u"_elseTrailingComments")) + u"}";
    } else if (t == u"Break") {
        body = u"break";
    } else if (t == u"Continue") {
        body = u"continue";
    } else if (t == u"Return") {
        const Value value = jsv::truthy(source) ? field(source, u"value") : field(plan, u"value");
        body = jsv::truthy(value) ? u"return " + text(format_let_expr(value, options)) : JsString(u"return");
    } else if (t == u"VarAssign") {
        // A `let` inside a block body
        body = u"let " + text(field(plan, u"name")) + u" = " + text(format_let_binding(field(plan, u"expr"), options));
    } else {
        return JsString();
    }
    // A block-level VarAssign is the parser node itself
    const Value comment_owner = jsv::truthy(source) ? source : plan;
    std::vector<JsString> parts;
    push_comments(parts, field(comment_owner, u"leadingComments"));
    parts.push_back(body);
    return join_text(parts, u"\n");
}

// The `_id:` keyword a builtin step writes back, or an empty text. An
// override that holds an `_id` key takes precedence over the step's, and a
// null or undefined one removes the id, as for an effect call.
JsString builtin_id_part(const Value& step, const Value& step_override) {
    const Value id = has_own(step_override, u"_id") ? own(step_override, u"_id") : field(field(step, u"args"), u"_id");
    return id.is_string() ? u"_id: " + format_string_literal(id.as_string()) : JsString();
}

// The code of a builtin step other than a subchain bracket. Reads have a
// positional form with neither `_skip` nor `_id` and a keyword form with
// either, so a call never mixes the two forms.
JsString builtin_code(const JsString& op, const Value& step, const Value& step_override) {
    const Value args = field(step, u"args");
    const JsString id = builtin_id_part(step, step_override);
    const auto name = [&](const char16_t* key) { return text(name_or_self(field(args, key))); };
    if (op == u"_write") return u"write(" + name(u"tex") + (id.empty() ? JsString() : u", " + id) + u")";
    if (op == u"_write3d") {
        return u"write3d(" + name(u"tex3d") + u", " + name(u"geo") + (id.empty() ? JsString() : u", " + id) + u")";
    }
    // Overrides take precedence over the step's own `_skip`.
    const Value skip_override = field(step_override, u"_skip");
    const bool skip = jsv::strict_equals(skip_override.is_undefined() ? field(args, u"_skip") : skip_override, Value(true));
    const JsString lead = id.empty() ? JsString() : id + u", ";
    const JsString tail = skip ? JsString(u", _skip: true)") : JsString(u")");
    const bool keywords = skip || !id.empty();
    if (op == u"_read") return keywords ? u"read(" + lead + u"surface: " + name(u"tex") + tail : u"read(" + name(u"tex") + u")";
    return keywords ? u"read3d(" + lead + u"tex3d: " + name(u"tex3d") + u", geo: " + name(u"geo") + tail
                    : u"read3d(" + name(u"tex3d") + u", " + name(u"geo") + u")";
}

// Writes an effect step as a call, with its edits.
JsString effect_code(const Value& step, const Value& step_override, const Value& search, const UnparseOptions& options,
                     const UnparseOptions& plan_options, int indent, const EffectRegistry& registry) {
    const Value op = jsv::get(step, u"op"), args = field(step, u"args");
    const JsString op_name = text(op);
    const Value effect_def = effect_definition(step, options);
    const Value namespace_value = field(step, u"namespace");
    const Value call_ns = fallback(field(namespace_value, u"call"), namespace_value);
    const bool from_override = jsv::strict_equals(field(call_ns, u"fromOverride"), Value(true));
    const Value from_namespace =
        from_override ? fallback(field(call_ns, u"resolved"),
                                 fallback(field(call_ns, u"name"), field(namespace_value, u"resolved")))
                      : Value::null();
    JsString call_name = op_name;
    for (const auto& ns : jsv::iterate(search, u"searchNamespaces")) {
        if (!op.is_string()) {
            if (nullish(op)) throw jsv::cannot_read(op, u"startsWith");
            throw jsv::not_a_function(u"callName.startsWith");
        }
        const JsString prefix = text(ns) + u".";
        if (call_name.rfind(prefix, 0) == 0) {
            call_name.erase(0, prefix.size());
            break;
        }
    }
    if (jsv::truthy(from_namespace)) {
        const JsString prefix = text(from_namespace) + u".";
        if (call_name.rfind(prefix, 0) == 0) call_name.erase(0, prefix.size());
    }
    // A call of a let's name is written by that name. An `_id:` the let holds
    // stays in the let.
    const Value let_call = field(step, u"letCall");
    const bool as_let_call = jsv::truthy(let_call) && jsv::strict_equals(op, field(step, u"letCallOp"))
        && options.keep_let_names.value_or(false) && options.visible_lets.count(text(let_call)) > 0;
    if (as_let_call) call_name = text(let_call);

    // What a call of a let's name writes: the parameters written where it is
    // called, and a seed pinned on it. A seed written in the let stays in the
    // let. A value a host changed in place on the step is written at the call,
    // so the edit is kept and the let form with it. A value the host deleted is
    // written back as the default. A value the host changed or deleted is no
    // longer drawn or inherited.
    std::set<JsString> let_keys;
    std::vector<JsString> deleted, edited;
    const auto has = [](const std::vector<JsString>& list, const JsString& key) {
        return std::find(list.begin(), list.end(), key) != list.end();
    };
    if (as_let_call) {
        for (const char16_t* list : {u"letCallKeys", u"pinnedSeeds"}) {
            const Value keys = field(step, list);
            for (const Value& key : items_of(keys)) let_keys.insert(text(key));
        }
        const Value compiled_args = field(step, u"letCallArgs");
        if (compiled_args.is_object()) {
            for (const auto& [key, compiled_key] : jsv::entries(compiled_args)) {
                if (!has_own(args, key)) deleted.push_back(key);
                else if (!jsv::strict_equals(Value(argValueKey(own(args, key))), compiled_key)) edited.push_back(key);
            }
            let_keys.insert(deleted.begin(), deleted.end());
            let_keys.insert(edited.begin(), edited.end());
        }
    }

    Object random_sources, inherited_seeds;
    jsv::spread_into(random_sources, field(step, u"randomSources"));
    jsv::spread_into(inherited_seeds, field(step, u"inheritedSeeds"));
    const auto set_by_host = [&](const JsString& key) {
        random_sources.erase(key);
        inherited_seeds.erase(key);
    };
    for (const JsString& key : deleted) set_by_host(key);
    for (const JsString& key : edited) set_by_host(key);

    Object kwargs;
    const Value source_call = field(step, u"sourceCall");
    const Value source_kwargs = field(source_call, u"kwargs");
    const Value source_values = field(step, u"sourceArgValues");
    if (jsv::truthy(args)) {
        for (const auto& [key, val] : jsv::entries(args)) {
            if (key == u"from" || key == u"temp") continue;
            if (key == u"_skip" && !jsv::strict_equals(val, Value(true))) continue;
            if (key == u"_id" && as_let_call && jsv::truthy(field(step, u"letCallIdFromLet"))) continue;
            if (key == u"_drawOp" && as_let_call && jsv::truthy(field(step, u"letCallDrawOpFromLet"))) continue;
            // The let supplies what is not written where it is called.
            if (as_let_call && (key.empty() || key[0] != u'_') && !let_keys.count(key)) continue;
            const Value kind = field(val, u"kind");
            const bool temp = jsv::strict_equals(kind, Value(u"temp"));
            const Value written = own(source_kwargs, key);
            if (jsv::is_object_like(val) && jsv::truthy(kind) && !temp) {
                jsv::set_plain(kwargs, key, field(val, u"name"));
            } else if (!temp && is(written, u"Ident") && options.visible_lets.count(text(field(written, u"name"))) > 0
                       && jsv::strict_equals(own(source_values, key), Value(argValueKey(val)))) {
                Object reference;
                reference.set(u"_varRef", field(written, u"name"));
                jsv::set_plain(kwargs, key, Value(std::move(reference)));
            } else {
                jsv::set_plain(kwargs, key, val);
            }
        }
    }
    const Value specs = fallback(field(effect_def, u"globals"), Value(Object{}));
    // Without an effect definition, the op schema the validator filled default
    // values from, so kwargs that merely repeat a default stay out.
    const Value schema = jsv::truthy(effect_def) ? Value(Object{}) : specs_for(registry.getOp(JsText(op_name)));
    for (const JsString& key : deleted) {
        const Value spec = own(specs, key);
        const Value def = field(nullish(spec) ? own(schema, key) : spec, u"default");
        if (!def.is_undefined()) kwargs.set(key, def);
    }

    for (const auto& [key, val] : jsv::entries(step_override)) {
        const Value arg = own(args, key);
        const bool meta = !key.empty() && key[0] == u'_';
        // A host supplies the current value of every visible parameter as an
        // override. An unchanged copy does not replace the let reference
        // recovered above.
        const Value* current = kwargs.find(key);
        if (current && jsv::truthy(field(*current, u"_varRef")) && same_text(val, arg)) continue;
        // A call of a let's name writes an override only where it changes the
        // value, and keeps it even at the default.
        if (as_let_call && !meta && !let_keys.count(key)) {
            if (same_text(val, arg)) continue;
            let_keys.insert(key);
        }
        // An override that changes a drawn value replaces its random call; one
        // that repeats the drawn value keeps the call. An edited inherited seed
        // becomes the effect's own seed.
        if ((random_sources.has(key) || inherited_seeds.has(key)) && !same_text(val, arg)) set_by_host(key);
        // With an effect definition, only its parameters are written: this
        // keeps internal tracking values and stale values out of the source.
        if (meta || !jsv::truthy(effect_def) || !own(specs, key).is_undefined()) jsv::set_plain(kwargs, key, val);
    }

    // A positional hex colour may splat across r, g and b at a let call. Keep
    // the single authored colour when every component is unchanged.
    Array leading;
    const Value positional_params = field(step, u"sourcePositionalParams");
    const Value source_args = field(source_call, u"args");
    if (as_let_call && positional_params.is_array() && source_args.is_array()) {
        std::map<double, Value> by_position;
        for (const Value& entry : positional_params.as_array()) {
            by_position.emplace(jsv::to_number(jsv::get(entry, u"0")), jsv::get(entry, u"1"));
        }
        for (const auto& [index, names] : by_position) {
            if (index != static_cast<double>(leading.size()) || index >= static_cast<double>(source_args.as_array().size())) continue;
            const Value& source = source_args.as_array()[static_cast<size_t>(index)];
            if (!is(source, u"Color")) continue;
            const Array& keys = items_of(names);
            const bool unchanged = std::all_of(keys.begin(), keys.end(), [&](const Value& name) {
                const JsString key = text(name);
                const Value* current = kwargs.find(key);
                return !has(deleted, key) && !has(edited, key) && current && same_text(*current, own(args, key));
            });
            if (!unchanged) continue;
            leading.push_back(source);
            for (const Value& name : keys) kwargs.erase(text(name));
        }
    }

    for (const char16_t* key : {u"volumeSize", u"stateSize"}) {
        if (kwargs.has(key) && is_inherited_size(specs, key)) kwargs.erase(key);
    }

    Object call;
    // A let that skips the element supplies `_skip: true` to every call of its
    // name. When the host un-skipped this call, the call writes `_skip: false`:
    // the let would otherwise skip it again on reopen.
    if (as_let_call && jsv::truthy(field(step, u"letSkips"))) {
        const Value* skip = kwargs.find(u"_skip");
        if (!skip || !jsv::strict_equals(*skip, Value(true))) {
            kwargs.set(u"_skip", Value(false));
            call.set(u"writeSkipFalse", Value(true));
        }
    }
    call.set(u"name", Value(call_name));
    call.set(u"kwargs", Value(std::move(kwargs)));
    call.set(u"args", Value(Array{}));
    if (!leading.empty()) call.set(u"leadingArgs", Value(std::move(leading)));
    if (const Value sources = field(step, u"argSources"); jsv::truthy(sources)) call.set(u"argSources", sources);
    call.set(u"randomSources", Value(std::move(random_sources)));
    call.set(u"inheritedSeeds", Value(std::move(inherited_seeds)));
    call.set(u"authoredSeeds", field(step, u"authoredSeeds"));
    if (as_let_call) {
        Array keep;
        for (const JsString& key : let_keys) keep.emplace_back(key);
        call.set(u"keepKeys", Value(std::move(keep)));
    }
    UnparseOptions call_options = plan_options;
    call_options.specs = specs;
    call_options.schema_specs = schema;
    call_options.indent = Value(indent);
    const JsString code = unparse_call(Value(std::move(call)), call_options);
    // Wrap in from(namespace, call) for cross-namespace references. A call of a
    // let's name resolves the variable, not a namespace; any from() override
    // belongs on the let's declaration.
    if (as_let_call) return code;
    return jsv::truthy(from_namespace) ? u"from(" + text(from_namespace) + u", " + code + u")" : code;
}
}

JsString unparse(const Value& compiled, const Value& override_input, const UnparseOptions& options_input,
                 const EffectRegistry& registry) {
    DepthGuard guard;
    if (!jsv::is_object_like(compiled)) return JsString();
    const Value overrides = jsv::is_object_like(override_input) ? override_input : Value(Object{});
    UnparseOptions options = options_input;
    // The typed slot of a call argument comes from the effect registry.
    if (!options.registry) options.registry = &registry;
    options.enums = normalised_enums(options.enums, registry);
    if (!jsv::truthy(options.enums)) {
        Object merged = registry.enums().std().raw().as_object();
        merge_enums(merged, registry.enums().project().raw());
        options.enums = Value(merged);
    }
    // In a program that draws, an element from a let draws under the let's
    // key, so a save writes each use of a let by name: written inline, it
    // would draw as an element of the body.
    if (!options.keep_let_names) options.keep_let_names = program_draws(compiled);
    if (auto edits = source_call_edits(compiled, overrides, options, registry); !edits.empty()) {
        options.source_call_edits = std::make_shared<const std::map<size_t, SourceCallEdit>>(std::move(edits));
    }
    std::vector<JsString> lines;
    const Value search = fallback(field(compiled, u"searchNamespaces"), Value(Array{}));

    // Each directive is written after the comments that were written before
    // it, so a program's header comments stay above its `search`.
    const Value directive_comments = field(compiled, u"directiveComments");
    const auto directive = [&](const char16_t* keyword, const JsString& value) {
        push_comments(lines, own(directive_comments, keyword));
        lines.push_back(JsString(keyword) + u" " + value);
    };
    bool has_directive = false;
    if (jsv::to_number(jsv::member(search, u"length")) > 0 && !jsv::truthy(options.omit_search_directive)) {
        if (!search.is_array()) throw jsv::not_a_function(u"searchNamespaces.join");
        directive(u"search", jsv::join(search.as_array(), u", "));
        has_directive = true;
    }
    // The shaders pragma comes right after search, and the seed directive
    // after every other directive.
    for (const char16_t* keyword : {u"shaders", u"migration", u"gamut", u"seed"}) {
        const Value value = field(compiled, keyword);
        if (value.is_undefined()) continue;
        directive(keyword, text(value));
        has_directive = true;
    }
    if (has_directive) lines.emplace_back();

    // Keep statement order: each let is written before the first remaining
    // plan that followed it in the source. A let's `planIndex` points into
    // `compiled.planOrder`, the plans in source order. Without them, every
    // let comes before the plans.
    const Value plans_value = field(compiled, u"plans");
    const Array& plans = items_of(plans_value);
    const Value order_value = field(compiled, u"planOrder");
    const Array& plan_order = order_value.is_array() ? order_value.as_array() : plans;
    // The reference matches plans by object identity (Set(plans) plus
    // indexOf). The compiled value reaches this unparser through copies, so
    // identity by address is meaningless; match by a fingerprint that
    // includes the plan's non-enumerable members (its `source` statement),
    // which equal plans share.
    auto plan_key = [](const Value& plan) {
        std::string key = json::stringify(plan);
        const Object& object = plan.as_object();
        for (const JsString& hidden : object.hidden_keys())
            if (const Value* value = object.find(hidden)) key += "|" + js_to_utf8(hidden) + "=" + json::stringify(*value);
        return key;
    };
    std::optional<std::map<std::string, size_t>> plan_at;
    const auto place_at = [&](const Value& plan_index) -> size_t {
        if (plans.empty()) return 0;
        const double start = plan_index.is_number() ? plan_index.as_number() : 0.0;
        if (!(start < static_cast<double>(plan_order.size()))) return plans.size();
        const size_t first = static_cast<size_t>(std::max(0.0, start));
        // planOrder holds the plans in source order. Callers may mutate plans
        // in place (routing overrides, inserted steps) without changing the
        // count; the source plan k then still sits at index k. Only a host
        // that removed plans makes the counts differ, and there the
        // fingerprint scan finds the first surviving source plan.
        if (plan_order.size() == plans.size()) return first;
        if (!plan_at) {
            plan_at.emplace();
            for (size_t i = 0; i < plans.size(); ++i)
                if (plans[i].is_object()) plan_at->emplace(plan_key(plans[i]), i);
        }
        for (size_t k = first; k < plan_order.size(); ++k) {
            if (!plan_order[k].is_object()) continue;
            if (const auto found = plan_at->find(plan_key(plan_order[k])); found != plan_at->end()) return found->second;
        }
        return plans.size();
    };
    Array declarations;
    for (const char16_t* key : {u"vars", u"parts"}) {
        const Value list = field(compiled, key);
        for (const Value& item : items_of(list))
            if (item.is_object()) declarations.push_back(item);
    }
    const auto written_before = [](const Value& a, const Value& b) {
        const auto index = [](const Value& v) {
            const Value at = field(v, u"planIndex");
            return nullish(at) ? 0.0 : jsv::to_number(at);
        };
        return index(a) < index(b);
    };
    std::stable_sort(declarations.begin(), declarations.end(), written_before);
    std::map<size_t, Array> vars_before;
    for (const Value& v : declarations) vars_before[place_at(field(v, u"planIndex"))].push_back(v);
    auto emit_vars = [&](size_t at) {
        auto group = vars_before.find(at);
        if (group == vars_before.end()) return;
        if (!lines.empty() && !lines.back().empty()) lines.emplace_back();
        for (const Value& v : group->second) {
            push_comments(lines, field(v, u"leadingComments"));
            if (is(v, u"PartDecl")) {
                Object decl = v.as_object();
                decl.erase(u"leadingComments");
                lines.push_back(SourceWriter(options).statement(Value(std::move(decl))));
                continue;
            }
            const Value name = field(v, u"name");
            lines.push_back(u"let " + text(name) + u" = " + text(format_let_binding(field(v, u"expr"), options)));
            options.visible_lets.insert(text(name));
        }
        // Blank line separator after a let block that comes before a plan
        if (at < plans.size() || plans.empty()) lines.emplace_back();
    };
    // Emit the let declarations written before the first plan
    emit_vars(0);

    // Track global step index across all plans
    size_t global_index = 0;

    // Process each plan
    for (size_t pi = 0; pi < plans.size(); ++pi) {
        const Value& plan = plans[pi];
        const bool last_plan = pi + 1 == plans.size();
        if (pi > 0) emit_vars(pi);
        if (!jsv::is_object_like(plan)) continue;
        const Value chain = field(plan, u"chain");
        if (const Value source = field(plan, u"source"); has_structure(source)) {
            lines.push_back(SourceWriter(options).statement(source));
            if (!last_plan) lines.emplace_back();
            global_index += items_of(chain).size();
            continue;
        }
        if (!chain.is_array()) {
            // Branch, Break, Continue, Return, or a block `let`
            if (is(plan, u"VarAssign")) options.visible_lets.insert(text(field(plan, u"name")));
            JsString statement = unparse_control_flow(plan, search, options, registry);
            if (!statement.empty()) {
                lines.push_back(statement);
                if (!last_plan) lines.emplace_back();
            }
            continue;
        }
        const auto& steps = chain.as_array();
        if (steps.empty()) continue;
        // The compiler flattens inline surface producers into the plan. Rebuild
        // those dependency chains as arguments, retaining each producer's edits.
        std::vector<StepEntry> steps_by_temp;
        for (size_t i = 0; i < steps.size(); ++i) {
            if (!jsv::is_object_like(steps[i])) continue;
            Value temp = field(steps[i], u"temp");
            Value step_override = fallback(override_at(overrides, global_index + i), Value(Object{}));
            bool found = false;
            for (auto& entry : steps_by_temp)
                if (jsv::same_value_zero(entry.temp, temp)) {
                    entry.step = steps[i];
                    entry.override = step_override;
                    found = true;
                    break;
                }
            if (!found) steps_by_temp.push_back({temp, steps[i], step_override});
        }
        Array inline_temps;
        std::vector<std::pair<Value, JsString>> temp_let_names;
        for (const auto& entry : steps_by_temp) {
            Array args = jsv::values(fallback(field(entry.step, u"args"), Value(Object{})));
            for (const auto& val : args) {
                if (!jsv::strict_equals(field(val, u"kind"), Value(u"temp"))) continue;
                const Value let_name = field(val, u"sourceLet");
                if (let_name.is_string() && options.visible_lets.count(let_name.as_string()) > 0
                    && (!jsv::truthy(field(val, u"sourceLetPlain")) || *options.keep_let_names)) {
                    temp_let_names.emplace_back(field(val, u"index"), let_name.as_string());
                }
            }
            Array override_args = jsv::values(entry.override);
            args.insert(args.end(), override_args.begin(), override_args.end());
            for (const auto& val : args)
                if (jsv::strict_equals(field(val, u"kind"), Value(u"temp")))
                    collect_dependencies(steps_by_temp, field(val, u"index"), inline_temps);
        }
        std::vector<std::pair<Value, Value>> inline_code;
        UnparseOptions plan_options = options;
        plan_options.format_temp = [&](const Value& index) -> Value {
            for (const auto& [key, code] : inline_code)
                if (jsv::same_value_zero(key, index)) return code;
            Array dependencies;
            collect_dependencies(steps_by_temp, index, dependencies);
            Array nested_chain;
            Object nested_overrides;
            bool has_overrides = false;
            for (const auto& entry : steps_by_temp) {
                bool included = std::any_of(dependencies.begin(), dependencies.end(),
                                            [&](const Value& v) { return jsv::same_value_zero(v, entry.temp); });
                if (!included) continue;
                has_overrides = has_overrides || !jsv::keys(entry.override).empty();
                nested_overrides.set(utf8_to_js(std::to_string(nested_chain.size())), entry.override);
                nested_chain.push_back(entry.step);
            }
            const JsString* let_name = nullptr;
            for (const auto& [key, name] : temp_let_names)
                if (jsv::same_value_zero(key, index)) let_name = &name;
            Value code;
            if (let_name && !has_overrides) {
                code = Value(*let_name);
            } else {
                Object nested_plan;
                nested_plan.set(u"chain", Value(std::move(nested_chain)));
                Object nested;
                nested.set(u"searchNamespaces", search);
                nested.set(u"plans", Value(Array{Value(std::move(nested_plan))}));
                const Value program(std::move(nested));
                UnparseOptions nested_options = options;
                nested_options.multiline_kwargs = Value(false);
                nested_options.omit_search_directive = Value(true);
                const JsString written = unparse(program, Value(std::move(nested_overrides)), nested_options, registry);
                // A host supplies every parameter. Keep an unchanged use
                // named, and inline only when edits change this producer.
                const bool unchanged =
                    let_name && written == unparse(program, Value(Object{}), nested_options, registry);
                code = Value(unchanged ? *let_name : written);
            }
            inline_code.emplace_back(index, code);
            return code;
        };
        push_comments(lines, field(plan, u"leadingComments"));
        std::vector<std::vector<ChainElement>> chains;
        std::vector<ChainElement> current;
        bool in_sub = false;
        for (const auto& step : steps) {
            const size_t step_index = global_index++;
            if (!jsv::is_object_like(step)) continue;
            bool is_inline = std::any_of(inline_temps.begin(), inline_temps.end(),
                                         [&](const Value& v) { return jsv::same_value_zero(v, field(step, u"temp")); });
            if (is_inline) continue;
            const Value step_override = override_at(overrides, step_index);
            const JsString op_name = jsv::truthy(field(step, u"builtin")) ? text(field(step, u"op")) : JsString();
            const Value leading = field(step, u"leadingComments");
            if (op_name == u"_read" || op_name == u"_read3d") {
                // A read starts a new chain.
                if (!current.empty()) chains.push_back(std::exchange(current, {}));
                current.push_back({builtin_code(op_name, step, step_override), leading});
            } else if (op_name == u"_write" || op_name == u"_write3d") {
                current.push_back({builtin_code(op_name, step, step_override), leading});
            } else if (op_name == u"_subchain_begin") {
                const Value args = field(step, u"args");
                std::vector<JsString> fields;
                for (const char16_t* key : {u"name", u"id"}) {
                    const Value value = field(args, key);
                    if (jsv::truthy(value)) fields.push_back(JsString(key) + u": " + format_string_literal(text(value)));
                }
                current.push_back({u"subchain(" + join_text(fields, u", ") + u") {", leading, true});
                in_sub = true;
            } else if (op_name == u"_subchain_end") {
                current.push_back({u"}", Value(), false, true});
                in_sub = false;
            } else {
                const int indent = current.empty() ? 0 : in_sub ? 4 : 2;
                current.push_back({effect_code(step, step_override, search, options, plan_options, indent, registry), leading});
            }
        }
        if (!current.empty()) chains.push_back(std::move(current));
        std::vector<JsString> chunks;
        for (const auto& chunk : chains) chunks.push_back(join_chain(chunk));
        JsString line = join_text(chunks, u"\n\n");
        const Value& last = steps.back();
        bool ends_write = jsv::truthy(field(last, u"builtin")) && jsv::strict_equals(field(last, u"op"), u"_write");
        bool ends_write3d = jsv::truthy(field(last, u"builtin")) && jsv::strict_equals(field(last, u"op"), u"_write3d");
        Value write = field(plan, u"write");
        if (jsv::truthy(write) && !ends_write)
            line += u"\n  .write(" + text(write.is_string() ? write : jsv::get(write, u"name")) + u")";
        Value write3d = field(plan, u"write3d");
        if (jsv::truthy(write3d) && !ends_write3d)
            line += u"\n  .write3d(" + text(name_or_self(field(write3d, u"tex3d"))) + u", " +
                    text(name_or_self(field(write3d, u"geo"))) + u")";
        lines.push_back(line);
        if (!last_plan) lines.emplace_back();
    }
    // Emit the let declarations written after the last plan
    if (!plans.empty()) emit_vars(plans.size());
    Value render = field(compiled, u"render");
    if (jsv::truthy(render)) {
        lines.emplace_back();
        push_comments(lines, field(compiled, u"renderComments"));
        lines.push_back(u"render(" + text(render) + u")");
    }
    Value trailing = field(compiled, u"trailingComments");
    if (jsv::truthy(trailing) && jsv::to_number(jsv::member(trailing, u"length")) > 0)
        for (const auto& c : jsv::iterate(trailing, u"compiled.trailingComments"))
            lines.push_back(nullish(c) ? JsString() : text(c));
    return join_text(lines, u"\n");
}
JsString apply_parameter_updates(const JsString& dsl, const Value& compiled, const Value& updates,
                                 const EffectRegistry& registry) {
    if (!jsv::truthy(compiled) || !jsv::truthy(field(compiled, u"plans"))) return dsl;
    return unparse(compiled, updates, UnparseOptions{}, registry);
}
} // namespace libnoisemaker
