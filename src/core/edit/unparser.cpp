#include "core/edit/unparser.h"
#include "core/js/js_unicode.h"
#include "core/lang/enums.h"
#include "core/value/json.h"
#include "core/value/js_number.h"
#include <algorithm>
#include <cmath>
#include <functional>
#include <iterator>
#include <limits>
#include <locale>
#include <map>
#include <sstream>
#include <unordered_set>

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
Value element_id_value(const Value& value) {
    if (value.is_string()) return value;
    const Value inner = field(value, u"value");
    return is(value, u"String") && inner.is_string() ? inner : Value();
}
JsString builtin_id_part(const Value& args, const Value& override) {
    Value id = override.is_object() && override.as_object().find(u"_id") != nullptr
        ? field(override, u"_id") : field(args, u"_id");
    return id.is_string() ? u"_id: " + format_string_literal(id.as_string()) : JsString();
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
JsString hex_component(const Value& value, bool clamp) {
    double v = jsv::to_number(value) * 255.0;
    v = std::floor(v + 0.5);
    if (clamp && !std::isnan(v)) v = std::clamp(v, 0.0, 255.0);
    return jsv::pad_start(jsv::number_to_hex(v), 2, u'0');
}
Value hex_color(const Array& items, size_t count, bool clamp) {
    JsString out = u"#";
    for (size_t i = 0; i < count; ++i) out += hex_component(i < items.size() ? items[i] : Value(), clamp);
    return Value(out);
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
        return color ? hex_color(a, 3, true) : Value(u"vec3(" + format_list(a, options) + u")");
    if (all_numbers && a.size() == 4) return hex_color(a, 4, jsv::strict_equals(type, u"vec4") ? false : true);
    if (color && a.size() >= 3) return hex_color(a, 3, true);
    Array head;
    for (size_t i = 0; i < std::min<size_t>(3, a.size()); ++i) head.push_back(a[i]);
    return Value(u"vec3(" + format_list(head, options) + u")");
}
Value name_or(const Value& key, const std::vector<JsString>& names, const char16_t* fallback_name) {
    Array values;
    for (const auto& name : names) values.emplace_back(name);
    return fallback(jsv::get_v(Value(values), key), Value(fallback_name));
}
Value format_oscillator(const Value& v) {
    static const char16_t* names[] = {u"sine", u"tri", u"saw", u"sawInv", u"square", u"noise1d", u"noise2d"};
    Value ast = field(v, u"_ast");
    if (is(ast, u"Oscillator")) return format_let_expr(ast);
    Value kind = jsv::get(v, u"oscType");
    JsString name = text(name_or(kind, std::vector<JsString>(std::begin(names), std::end(names)), u"sine"));
    std::vector<JsString> parts{u"type: oscKind." + name};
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
        parts.push_back(u"zone: midiZone." + JsString(jsv::strict_equals(zone, 0) ? u"lower" : u"upper"));
    else
        parts.push_back(u"channel: " + text(channel));
    Value members = jsv::get(v, u"members");
    if (!members.is_undefined()) parts.push_back(u"members: " + text(members));
    Value mode = jsv::get(v, u"mode");
    JsString mode_name = text(name_or(mode, std::vector<JsString>(std::begin(names), std::end(names)), u"velocity"));
    if (mode_name != u"velocity") parts.push_back(u"mode: midiMode." + mode_name);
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
    std::vector<JsString> parts{u"band: audioBand." +
                                text(name_or(band, std::vector<JsString>(std::begin(names), std::end(names)), u"low"))};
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
    if (is(value, u"Read")) {
        Value surface = field(value, u"surface"), id = element_id_value(field(value, u"_id"));
        JsString target = text(fallback(field(surface, u"name"), surface));
        return Value(id.is_string() ? u"read(_id: " + format_string_literal(id.as_string()) + u", surface: " + target + u")"
                                    : u"read(" + target + u")");
    }
    if (is(value, u"Read3D")) {
        Value t = field(value, u"tex3d"), g = field(value, u"geo"), id = element_id_value(field(value, u"_id"));
        JsString out = u"read3d(";
        if (id.is_string()) out += u"_id: " + format_string_literal(id.as_string()) + u", tex3d: ";
        out += text(fallback(field(t, u"name"), t));
        if (jsv::truthy(g)) out += (id.is_string() ? u", geo: " : u", ") + text(fallback(field(g, u"name"), g));
        return Value(out + u")");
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
            if (std::all_of(a.begin(), a.end(), [](const Value& x) { return x.is_number(); }))
                return format_array(a, field(spec, u"type"), options);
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
    // The reference applies String.prototype.toLowerCase() to the whole string before splitting on 'e'.
    source = js::toLowerCase(source);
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
    Value choices = field(spec, u"choices");
    if (jsv::truthy(choices) && value.is_number())
        for (const auto& [name, item] : jsv::entries(choices))
            if (!name.empty() && name.back() != u':' && jsv::strict_equals(item, value)) {
                JsString n = name;
                if (n.size() >= 4 && n.substr(n.size() - 4) == u"Enum") n.resize(n.size() - 4);
                return Value(n);
            }
    Value enum_spec = field(spec, u"enum");
    if (jsv::truthy(enum_spec) && value.is_number()) {
        if (!enum_spec.is_string()) throw jsv::not_a_function(u"enumPath.split");
        Value node = options.enums;
        JsString path = enum_spec.as_string();
        size_t pos = 0;
        while (pos <= path.size()) {
            auto end = path.find(u'.', pos);
            node = field(node, path.substr(pos, end == JsString::npos ? JsString::npos : end - pos));
            if (end == JsString::npos) break;
            pos = end + 1;
        }
        for (const auto& [name, item] : jsv::entries(node)) {
            Value candidate = jsv::has_property(item, u"value") ? field(item, u"value") : item;
            if (jsv::strict_equals(candidate, value)) return Value(name);
        }
    }
    if (jsv::truthy(enum_spec) && value.is_string()) {
        JsString prefix = text(enum_spec) + u".";
        if (value.as_string().rfind(prefix, 0) == 0) return Value(value.as_string().substr(prefix.size()));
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
        if (!s.empty() && s[0] == u'#') return value;
        bool quoted = jsv::strict_equals(type, u"string") || (!identifier(s) && !enum_path(s));
        if (quoted) return Value(format_string_literal(s));
        return value;
    }
    if (value.is_array()) return format_array(value.as_array(), type, options);
    if (value.is_object()) return format_object(value, spec, options);
    return Value(jsv::to_string(value));
}
JsString unparse_call(const Value& call, const UnparseOptions& options) {
    Value name = jsv::get(call, u"name");
    std::vector<Value> parts;
    Value specs = jsv::truthy(options.specs) ? options.specs : Value(Object{});
    bool multiline = !jsv::strict_equals(options.multiline_kwargs, Value(false));
    double base = jsv::is_finite_number(options.indent) ? options.indent.as_number() : 0;
    JsString parent_indent = jsv::repeat(u" ", std::max(0.0, base));
    JsString child_indent = jsv::repeat(u" ", std::max(0.0, base + 2));
    const auto format_argument = [&](const Value& value, const Value& spec, const Value& source = Value()) {
        if (options.let_arguments && jsv::truthy(field(value, u"type"))) {
            if (is(value, u"Color")) {
                const Value color = field(value, u"value");
                return hex_color(color.as_array(), color.as_array().size() > 3 && jsv::to_number(color.as_array()[3]) < 1 ? 4 : 3, true);
            }
            return format_let_expr(value, options);
        }
        return format_value(value, spec, options, source);
    };
    Value kwargs = jsv::get(call, u"kwargs");
    const Value element_id = element_id_value(field(kwargs, u"_id"));
    if (element_id.is_string()) parts.emplace_back(u"_id: " + format_string_literal(element_id.as_string()));
    size_t kwarg_count = jsv::truthy(kwargs) ? jsv::keys(kwargs).size() : 0;
    if (kwarg_count)
        for (const auto& [key, value] : jsv::entries(kwargs)) {
            if (key == u"_id" && (element_id.is_string() || value.is_null() || value.is_undefined())) continue;
            if (key == u"_skip" && jsv::strict_equals(value, Value(false))) continue;
            Value spec = fallback(jsv::member(specs, key), Value::null());
            Value default_spec = jsv::truthy(spec) ? spec : fallback(field(options.schema_specs, key), Value::null());
            Value source_form = field(field(call, u"argSources"), key);
            if (jsv::truthy(default_spec)) {
                Value def = field(default_spec, u"default");
                if (!def.is_undefined()) {
                    Value formatted = format_argument(value, spec, source_form);
                    Value formatted_default = format_value(def, spec, options);
                    bool explicit_none = jsv::strict_equals(field(spec, u"type"), u"surface") &&
                                         jsv::strict_equals(formatted, u"none") &&
                                         !jsv::strict_equals(formatted_default, u"none");
                    if (jsv::strict_equals(formatted, formatted_default) && !explicit_none) continue;
                }
            }
            parts.emplace_back(key + u": " + text(format_argument(value, spec, source_form)));
        }
    Value args = jsv::get(call, u"args");
    if (jsv::truthy(args) && jsv::to_number(field(args, u"length")) > 0)
        for (const auto& arg : jsv::iterate(args, u"call.args"))
            parts.push_back(format_argument(arg, Value::null()));
    bool has_kwargs = kwarg_count > 0 && !parts.empty();
    JsString op = text(name);
    if (multiline && has_kwargs && parts.size() > 2) {
        std::vector<JsString> lines;
        for (const auto& part : parts) lines.push_back(child_indent + text(part));
        return op + u"(\n" + join_text(lines, u",\n") + u"\n" + parent_indent + u")";
    }
    return op + u"(" + jsv::join(parts, u", ") + u")";
}
JsString unparse_chain(const Value& chain, const UnparseOptions& options) {
    if (chain.is_null() || chain.is_undefined()) throw jsv::cannot_read(chain, u"map");
    if (!chain.is_array()) throw jsv::not_a_function(u"chain.map");
    std::vector<JsString> parts;
    for (size_t i = 0; i < chain.as_array().size(); ++i) {
        UnparseOptions o = options;
        o.indent = Value(i ? 2 : 0);
        parts.push_back(unparse_call(chain.as_array()[i], o));
    }
    return join_text(parts, u"\n  .");
}
namespace {
Value numeric_node(const Value& node) { return is(node, u"Number") ? field(node, u"value") : Value(); }
JsString decoded_literal(const Value& raw) {
    JsString s = text(raw);
    Value parsed = jsv::json_parse_string_body(s);
    if (parsed.is_string()) return parsed.as_string();
    JsString out;
    auto append_escape = [&](const JsString& next) {
        if (next.size() != 1) {
            out.push_back(u'\\');
            out += next;
            return;
        }
        char16_t ch = next[0];
        switch (ch) {
            case u'\'':
                out.push_back(u'\'');
                break;
            case u'"':
                out.push_back(u'"');
                break;
            case u'\\':
                out.push_back(u'\\');
                break;
            case u'n':
                out.push_back(u'\n');
                break;
            case u'r':
                out.push_back(u'\r');
                break;
            case u't':
                out.push_back(u'\t');
                break;
            case u'b':
                out.push_back(u'\b');
                break;
            case u'f':
                out.push_back(u'\f');
                break;
            case u'v':
                out.push_back(u'\v');
                break;
            case u'0':
                out.push_back(u'\0');
                break;
            default:
                out.push_back(u'\\');
                out.push_back(ch);
                break;
        }
    };
    if (!raw.is_string()) {
        double length = jsv::to_number(jsv::member(raw, u"length"));
        for (size_t i = 0; static_cast<double>(i) < length && i < 10000; ++i) {
            Value item = jsv::get_v(raw, Value(static_cast<double>(i)));
            if (jsv::strict_equals(item, Value(u"\\")) && static_cast<double>(i + 1) < length) {
                append_escape(text(jsv::get_v(raw, Value(static_cast<double>(++i)))));
            } else
                out += text(item);
        }
        return out;
    }
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] != u'\\' || i + 1 >= s.size()) {
            out.push_back(s[i]);
            continue;
        }
        char16_t next = s[++i];
        switch (next) {
            case u'\'':
                out.push_back(u'\'');
                break;
            case u'"':
                out.push_back(u'"');
                break;
            case u'\\':
                out.push_back(u'\\');
                break;
            case u'n':
                out.push_back(u'\n');
                break;
            case u'r':
                out.push_back(u'\r');
                break;
            case u't':
                out.push_back(u'\t');
                break;
            case u'b':
                out.push_back(u'\b');
                break;
            case u'f':
                out.push_back(u'\f');
                break;
            case u'v':
                out.push_back(u'\v');
                break;
            case u'0':
                out.push_back(u'\0');
                break;
            default:
                out.push_back(u'\\');
                out.push_back(next);
                break;
        }
    }
    return out;
}
JsString quoted_decoded(const Value& raw) { return jsv::quote_json_utf16(decoded_literal(raw)); }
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
    JsString type = u"oscKind.sine";
    if (is(kind, u"Member") && jsv::truthy(field(kind, u"path"))) {
        // Rewrite the namespace to oscKind only where oscKind has the same name
        // (oscType.linear has no oscKind.linear); otherwise keep the path as
        // written so it resolves to the same kind.
        static const Enums standard;
        Value path = field(kind, u"path");
        Value name = last_segment(path);
        if (standard.std().value(u"oscKind").toObject().contains(jsv::to_property_key(name)))
            type = u"oscKind." + text(name);
        else if (path.is_array())
            type = jsv::join(path.as_array(), u".");
        else
            throw jsv::not_a_function(u"expr.oscType.path.join");
    } else if (is(kind, u"Ident"))
        type = text(field(kind, u"name"));
    else if (is(kind, u"Number")) {
        Value n = field(kind, u"value");
        static const char16_t* names[] = {u"sine", u"tri", u"saw", u"sawInv", u"square", u"noise1d", u"noise2d"};
        constexpr double count = std::size(names);
        if (n.is_number() && n.as_number() >= 0 && n.as_number() < count && std::floor(n.as_number()) == n.as_number())
            type = u"oscKind." + JsString(names[static_cast<int>(n.as_number())]);
    }
    std::vector<JsString> parts{u"type: " + type};
    for (const auto& [key, def] : std::initializer_list<std::pair<const char16_t*, double>>{
             {u"min", 0}, {u"max", 1}, {u"speed", 1}, {u"offset", 0}, {u"seed", 1}})
        push_if_non_default(parts, key, field(expr, key), def, options);
    return Value(u"osc(" + join_text(parts, u", ") + u")");
}
Value format_let_midi(const Value& expr, const UnparseOptions& options) {
    std::vector<JsString> parts;
    Value channel = field(expr, u"channel");
    if (jsv::truthy(channel)) parts.push_back(u"channel: " + text(format_let_expr(channel, options)));
    Value mode = field(expr, u"mode");
    JsString mode_text;
    if (is(mode, u"Member") && jsv::truthy(field(mode, u"path"))) {
        JsString n = text(last_segment(field(mode, u"path")));
        if (n != u"velocity") mode_text = u"midiMode." + n;
    } else if (is(mode, u"Ident"))
        mode_text = text(field(mode, u"name"));
    else if (is(mode, u"Number") && !jsv::strict_equals(field(mode, u"value"), 4))
        mode_text = text(field(mode, u"value"));
    if (!mode_text.empty()) parts.push_back(u"mode: " + mode_text);
    for (const auto& [key, def] :
         std::initializer_list<std::pair<const char16_t*, double>>{{u"min", 0}, {u"max", 1}, {u"sensitivity", 1}})
        push_if_non_default(parts, key, field(expr, key), def, options);
    for (const char16_t* key : {u"cc", u"nrpn", u"zone", u"members"})
        push_if_non_default(parts, key, field(expr, key), 0, options, false);
    for (const char16_t* key : {u"name", u"id"}) {
        Value n = field(expr, key);
        if (is(n, u"String")) parts.push_back(JsString(key) + u": " + quoted_decoded(field(n, u"value")));
    }
    return Value(u"midi(" + join_text(parts, u", ") + u")");
}
Value format_let_audio(const Value& expr, const UnparseOptions& options) {
    Value band = field(expr, u"band");
    std::vector<JsString> parts{u"band: " + (jsv::truthy(band)
                                                 ? (is(band, u"String") ? quoted_decoded(field(band, u"value"))
                                                                        : text(format_let_expr(band, options)))
                                                 : JsString(u"audioBand.low"))};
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

// Arrays in let bindings hold syntax nodes, before parameter normalization.
// Emit their original expression shapes, including nested lists and calls.
JsString format_array_expression(const Value& node) {
    DepthGuard guard;
    if (node.is_null() || node.is_undefined()) return u"null";
    const auto var = field(node, u"_varRef");
    if (var.is_string()) return var.as_string();
    const auto type = text(field(node, u"type"));
    const auto value = field(node, u"value");
    if (type == u"ArrayLiteral" || type == u"Chain") {
        std::vector<JsString> parts;
        for (const auto& item : jsv::iterate_anon(field(node, type == u"ArrayLiteral" ? u"elements" : u"chain"))) {
            parts.push_back(format_array_expression(item));
        }
        return type == u"ArrayLiteral" ? u"[" + join_text(parts, u", ") + u"]" : join_text(parts, u".");
    }
    if (type == u"Call" || type == u"Oscillator" || type == u"Midi" || type == u"Audio") {
        std::vector<JsString> parts;
        if (type == u"Call") {
            for (const auto& arg : jsv::iterate_anon(field(node, u"args"))) parts.push_back(format_array_expression(arg));
            for (const auto& [key, arg] : jsv::entries(fallback(field(node, u"kwargs"), Value(Object{})))) {
                parts.push_back(key + u": " + format_array_expression(arg));
            }
            return text(field(node, u"name")) + u"(" + join_text(parts, u", ") + u")";
        }
        const auto add = [&](const char16_t* name, const char16_t* key) {
            const auto arg = field(node, key);
            if (!arg.is_undefined()) parts.push_back(JsString(name) + u": " + format_array_expression(arg));
        };
        if (type == u"Oscillator") {
            add(u"type", u"oscType");
            for (const auto key : {u"min", u"max", u"speed", u"offset", u"seed"}) add(key, key);
            return u"osc(" + join_text(parts, u", ") + u")";
        }
        if (type == u"Midi") {
            for (const auto key : {u"channel", u"mode", u"min", u"max", u"sensitivity", u"cc", u"nrpn", u"zone", u"members", u"name", u"id"}) add(key, key);
            return u"midi(" + join_text(parts, u", ") + u")";
        }
        for (const auto key : {u"band", u"min", u"max", u"channel", u"name", u"id"}) add(key, key);
        return u"audio(" + join_text(parts, u", ") + u")";
    }
    if (type == u"Member") {
        const Value path = field(node, u"path");
        if (path.is_null() || path.is_undefined()) return u"";
        if (!path.is_array()) throw jsv::not_a_function(u"(node.path ?? []).join");
        return jsv::join(path.as_array(), u".");
    }
    if (type == u"Ident" || type == u"OutputRef" || type == u"VolRef" || type == u"GeoRef" || type == u"SourceRef"
        || type == u"MeshRef" || type == u"RgbaRef" || type == u"VelRef" || type == u"XyzRef") {
        return text(field(node, u"name"));
    }
    if (type == u"String") return u"\"" + text(value) + u"\"";
    if (type == u"Boolean") return jsv::truthy(value) ? u"true" : u"false";
    if (type == u"Color") {
        const Array channels = jsv::iterate(value, u"components");
        const bool alpha = channels.size() > 3 && !channels[3].is_undefined() && !(jsv::to_number(channels[3]) >= 1);
        return text(hex_color(channels, alpha ? 4 : 3, true));
    }
    if (type == u"Number") {
        double number = jsv::to_number(value);
        if (!std::isfinite(number)) return u"0";
        if (std::trunc(number) != number) {
            // Every finite double has at most 768 exact significant decimal
            // digits (a 53-bit significand times at most 5^1074). Read the
            // first discarded digit ourselves: JS toPrecision rounds ties
            // away from zero, whereas the stream formatter rounds to even.
            std::ostringstream exact;
            exact.imbue(std::locale::classic());
            exact.precision(767);
            exact << std::scientific << std::abs(number);
            const auto digits = exact.str();
            auto mantissa = std::stoull(digits.substr(0, 1) + digits.substr(2, 9));
            if (digits[11] >= '5') ++mantissa;
            const int exponent = std::stoi(digits.substr(digits.find('e') + 1)) - 9;
            std::istringstream parsed((std::signbit(number) ? "-" : "")
                                     + std::to_string(mantissa) + "e" + std::to_string(exponent));
            parsed.imbue(std::locale::classic());
            parsed >> number;
        }
        return format_lossless_number(number);
    }
    throw JsError(u"Error", u"unparse: no scene emitter for AST node type '" + type + u"'");
}
}
Value format_let_binding(const Value& expr, const UnparseOptions& options) {
    const Value calls = is(expr, u"Chain") ? field(expr, u"chain") : Value(Array{expr});
    if (calls.is_null() || calls.is_undefined()) throw jsv::cannot_read(calls, u"some");
    if (!calls.is_array()) throw jsv::not_a_function(u"calls.some");
    auto expression = [](const Value& value) { return is(value, u"Call") || is(value, u"Chain") || is(value, u"Ident"); };
    UnparseOptions binding_options = options;
    bool has_expression = false;
    for (const Value& call : calls.as_array()) {
        if (!is(call, u"Call")) continue;
        const Value args = field(call, u"args");
        if (!args.is_null() && !args.is_undefined() && !args.is_array())
            throw jsv::not_a_function(u"call.args?.some");
        if (args.is_array()) for (const Value& arg : args.as_array()) if (expression(arg)) has_expression = true;
        if (has_expression) break;
        for (const auto& [key, value] : jsv::entries(field(call, u"kwargs"))) {
            (void)key;
            if (expression(value)) has_expression = true;
        }
        if (has_expression) break;
    }
    if (has_expression) binding_options.let_arguments = true;
    return format_let_expr(expr, binding_options);
}
Value format_let_expr(const Value& expr, const UnparseOptions& options) {
    DepthGuard guard;
    if (!jsv::truthy(expr)) return Value(u"null");
    Value var = field(expr, u"_varRef");
    if (jsv::truthy(var)) return var;
    Value type = field(expr, u"type");
    if (!type.is_string()) return format_value(expr, Value::null(), options);
    const auto& t = type.as_string();
    if (t == u"ArrayLiteral") return Value(format_array_expression(expr));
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
        return Value(jsv::join(path.as_array(), u"."));
    }
    if (t == u"Oscillator") return format_let_oscillator(expr, options);
    if (t == u"Midi") return format_let_midi(expr, options);
    if (t == u"Audio") return format_let_audio(expr, options);
    if (t == u"Call") return Value(unparse_call(expr, options));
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
    return jsv::get(overrides, utf8_to_js(std::to_string(index)));
}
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
}
// The reference builds a Set from `compiled.plans` (or []) and iterates
// `compiled.vars` (or []). A truthy non-iterable value raises this
// TypeError before any output line is built.
JsString not_iterable_error(const Value& v) {
    if (v.is_object()) return u"object is not iterable (cannot read property Symbol(Symbol.iterator))";
    if (v.is_number()) return u"number " + jsv::to_string(v) + u" is not iterable (cannot read property Symbol(Symbol.iterator))";
    if (v.is_bool()) return u"boolean " + jsv::to_string(v) + u" is not iterable (cannot read property Symbol(Symbol.iterator))";
    return u"value is not iterable (cannot read property Symbol(Symbol.iterator))";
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
    const Value comments = field(comment_owner, u"leadingComments");
    if (comments.is_array())
        for (const auto& c : comments.as_array())
            parts.push_back(c.is_null() || c.is_undefined() ? JsString() : text(c));
    parts.push_back(body);
    return join_text(parts, u"\n");
}

JsString unparse(const Value& compiled, const Value& override_input, const UnparseOptions& options_input,
                 const EffectRegistry& registry) {
    DepthGuard guard;
    Value overrides = override_input.is_undefined() ? Value(Object{}) : override_input;
    UnparseOptions options = options_input;
    if (!jsv::truthy(options.enums)) options.enums = registry.enums().std().raw();
    std::vector<JsString> lines;
    Value search = fallback(jsv::get(compiled, u"searchNamespaces"), Value(Array{}));
    if (jsv::to_number(jsv::member(search, u"length")) > 0 && !jsv::truthy(options.omit_search_directive)) {
        if (!search.is_array()) throw jsv::not_a_function(u"searchNamespaces.join");
        lines.push_back(u"search " + jsv::join(search.as_array(), u", "));
        lines.emplace_back();
    }
    // Keep statement order: each let is written before the first remaining
    // plan that followed it in the source. A let's `planIndex` points into
    // `compiled.planOrder`, the plans in source order. Without them, every
    // let comes before the plans.
    Value plans = fallback(jsv::get(compiled, u"plans"), Value(Array{}));
    if (jsv::truthy(plans) && !plans.is_array() && !plans.is_string() && !plans.is_float32_array())
        throw JsError(u"TypeError", not_iterable_error(plans));
    double plan_count = jsv::to_number(jsv::member(plans, u"length"));
    Value plan_order = jsv::get(compiled, u"planOrder");
    if (!plan_order.is_array()) plan_order = plans;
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
    std::map<std::string, size_t> plan_at;
    for (size_t i = 0; static_cast<double>(i) < plan_count; ++i) {
        const Value plan = jsv::get_v(plans, Value(static_cast<double>(i)));
        if (!plan.is_object()) continue;
        plan_at.emplace(plan_key(plan), i);
    }
    // planOrder holds the plans in source order. Callers may mutate plans in
    // place (routing overrides, inserted steps) without changing the count;
    // the source plan k then still sits at index k. Only a host that removed
    // plans makes the counts differ, and there the fingerprint scan finds the
    // first surviving source plan.
    std::map<size_t, std::vector<Value>> vars_before;
    Value vars = jsv::get(compiled, u"vars");
    if (jsv::truthy(vars) && !vars.is_array() && !vars.is_string() && !vars.is_float32_array())
        throw JsError(u"TypeError", not_iterable_error(vars));
    if (vars.is_array())
        for (const Value& v : vars.as_array()) {
            size_t at = static_cast<size_t>(plan_count);
            Value plan_index = jsv::get(v, u"planIndex");
            const double start = plan_index.is_number() ? plan_index.as_number() : 0.0;
            const double order_length = jsv::to_number(jsv::member(plan_order, u"length"));
            if (order_length == plan_count) {
                at = static_cast<size_t>(start < plan_count ? start : plan_count);
            } else
            for (double k = start; k < order_length; ++k) {
                const Value plan = jsv::get_v(plan_order, Value(k));
                if (!plan.is_object()) continue;
                if (const auto found = plan_at.find(plan_key(plan)); found != plan_at.end()) {
                    at = found->second;
                    break;
                }
            }
            if (plan_count == 0) at = 0;
            vars_before[at].push_back(v);
        }
    auto emit_vars = [&](size_t at) {
        auto group = vars_before.find(at);
        if (group == vars_before.end()) return;
        if (!lines.empty() && !lines.back().empty()) lines.emplace_back();
        for (const Value& v : group->second) {
            Value comments = field(v, u"leadingComments");
            if (comments.is_array())
                for (const auto& c : comments.as_array())
                    lines.push_back(c.is_null() || c.is_undefined() ? JsString() : text(c));
            lines.push_back(u"let " + text(jsv::get(v, u"name")) + u" = " +
                            text(format_let_binding(jsv::get(v, u"expr"), options)));
        }
        // Blank line separator after a let block that comes before a plan
        if (static_cast<double>(at) < plan_count || plan_count == 0) lines.emplace_back();
    };
    // Emit the let declarations written before the first plan
    emit_vars(0);

    // Track global step index across all plans
    size_t global_index = 0;

    // Process each plan
    for (size_t pi = 0; static_cast<double>(pi) < plan_count; ++pi) {
        Value plan = jsv::get_v(plans, Value(static_cast<double>(pi)));
        if (pi > 0) emit_vars(pi);
        Value chain = jsv::get(plan, u"chain");
        if (!jsv::truthy(chain)) {
            // Branch, Break, Continue, Return, or a block `let`
            JsString statement = unparse_control_flow(plan, search, options, registry);
            if (!statement.empty()) {
                lines.push_back(statement);
                if (static_cast<double>(pi + 1) < plan_count) lines.emplace_back();
            }
            continue;
        }
        if (jsv::strict_equals(jsv::member(chain, u"length"), Value(0))) continue;
        if (!chain.is_array()) throw jsv::not_a_function(u"plan.chain.map");
        const auto& steps = chain.as_array();
        std::vector<StepEntry> steps_by_temp;
        for (size_t i = 0; i < steps.size(); ++i) {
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
        for (const auto& entry : steps_by_temp) {
            Array args = jsv::values(fallback(field(entry.step, u"args"), Value(Object{})));
            Array override_args = jsv::values(entry.override);
            args.insert(args.end(), override_args.begin(), override_args.end());
            for (const auto& val : args)
                if (jsv::strict_equals(field(val, u"kind"), Value(u"temp")))
                    collect_dependencies(steps_by_temp, field(val, u"index"), inline_temps);
        }
        std::vector<std::pair<Value, Value>> inline_code;
        UnparseOptions plan_options = options;
        plan_options.format_temp = [&, steps_by_temp, search, options](const Value& index) -> Value {
            for (const auto& [key, code] : inline_code)
                if (jsv::same_value_zero(key, index)) return code;
            Array dependencies;
            collect_dependencies(steps_by_temp, index, dependencies);
            Array nested_chain;
            Object nested_overrides;
            for (const auto& entry : steps_by_temp) {
                bool included = std::any_of(dependencies.begin(), dependencies.end(),
                                            [&](const Value& v) { return jsv::same_value_zero(v, entry.temp); });
                if (!included) continue;
                nested_overrides.set(utf8_to_js(std::to_string(nested_chain.size())), entry.override);
                nested_chain.push_back(entry.step);
            }
            Object nested_plan;
            nested_plan.set(u"chain", Value(std::move(nested_chain)));
            Object nested;
            nested.set(u"searchNamespaces", search);
            nested.set(u"plans", Value(Array{Value(std::move(nested_plan))}));
            UnparseOptions nested_options = options;
            nested_options.multiline_kwargs = Value(false);
            nested_options.omit_search_directive = Value(true);
            Value code(unparse(Value(std::move(nested)), Value(std::move(nested_overrides)), nested_options, registry));
            inline_code.emplace_back(index, code);
            return code;
        };
        Value comments = field(plan, u"leadingComments");
        if (comments.is_array())
            for (const auto& c : comments.as_array())
                lines.push_back(c.is_null() || c.is_undefined() ? JsString() : text(c));
        std::vector<std::vector<ChainElement>> chains;
        std::vector<ChainElement> current;
        bool in_sub = false;
        for (const auto& step : steps) {
            bool is_inline = std::any_of(inline_temps.begin(), inline_temps.end(),
                                         [&](const Value& v) { return jsv::same_value_zero(v, field(step, u"temp")); });
            if (is_inline) {
                ++global_index;
                continue;
            }
            Value op = jsv::get(step, u"op"), args = jsv::get(step, u"args");
            JsString op_name = text(op);
            bool builtin = jsv::truthy(jsv::get(step, u"builtin"));
            Value step_override = override_at(overrides, global_index);
            Value leading = field(step, u"leadingComments");
            auto add = [&](JsString code, bool begin = false, bool end = false) {
                current.push_back({std::move(code), leading, begin, end});
            };
            const JsString id_part = builtin_id_part(args, step_override);
            if (builtin && (op_name == u"_read" || op_name == u"_read3d")) {
                if (!current.empty()) {
                    chains.push_back(std::move(current));
                    current.clear();
                }
                bool skip = jsv::strict_equals(field(step_override, u"_skip"), Value(true)) ||
                            (field(step_override, u"_skip").is_undefined() &&
                             jsv::strict_equals(field(args, u"_skip"), Value(true)));
                if (op_name == u"_read") {
                    JsString tex = text(name_or_self(field(args, u"tex")));
                    add(skip || !id_part.empty() ? u"read(" + (id_part.empty() ? JsString() : id_part + u", ") + u"surface: " + tex + (skip ? u", _skip: true" : u"") + u")" : u"read(" + tex + u")");
                } else {
                    JsString tex = text(name_or_self(field(args, u"tex3d"))),
                             geo = text(name_or_self(field(args, u"geo")));
                    add(skip || !id_part.empty() ? u"read3d(" + (id_part.empty() ? JsString() : id_part + u", ") + u"tex3d: " + tex + u", geo: " + geo + (skip ? u", _skip: true" : u"") + u")"
                             : u"read3d(" + tex + u", " + geo + u")");
                }
                ++global_index;
                continue;
            }
            if (builtin && op_name == u"_write") {
                add(u"write(" + text(name_or_self(field(args, u"tex"))) + (id_part.empty() ? JsString() : u", " + id_part) + u")");
                ++global_index;
                continue;
            }
            if (builtin && op_name == u"_write3d") {
                add(u"write3d(" + text(name_or_self(field(args, u"tex3d"))) + u", " +
                    text(name_or_self(field(args, u"geo"))) + (id_part.empty() ? JsString() : u", " + id_part) + u")");
                ++global_index;
                continue;
            }
            if (builtin && op_name == u"_subchain_begin") {
                std::vector<JsString> fields;
                Value n = field(args, u"name"), id = field(args, u"id");
                if (jsv::truthy(n)) fields.push_back(u"name: " + format_string_literal(text(n)));
                if (jsv::truthy(id)) fields.push_back(u"id: " + format_string_literal(text(id)));
                add(u"subchain(" + join_text(fields, u", ") + u") {", true);
                in_sub = true;
                ++global_index;
                continue;
            }
            if (builtin && op_name == u"_subchain_end") {
                current.push_back({u"}", Value(), false, true});
                in_sub = false;
                ++global_index;
                continue;
            }
            Value effect_def = Value::null();
            if (options.get_effect_def) {
                Value ns = field(step, u"namespace");
                effect_def = options.get_effect_def(
                    op, fallback(field(ns, u"namespace"), fallback(field(ns, u"resolved"), Value::null())));
            }
            Value namespace_value = field(step, u"namespace");
            Value call_ns = fallback(field(namespace_value, u"call"), namespace_value);
            bool from_override = jsv::strict_equals(field(call_ns, u"fromOverride"), Value(true));
            Value from_namespace =
                from_override ? fallback(field(call_ns, u"resolved"),
                                         fallback(field(call_ns, u"name"), field(namespace_value, u"resolved")))
                              : Value::null();
            JsString call_name = op_name;
            for (const auto& ns : jsv::iterate(search, u"searchNamespaces")) {
                if (!op.is_string()) {
                    if (op.is_null() || op.is_undefined()) throw jsv::cannot_read(op, u"startsWith");
                    throw jsv::not_a_function(u"callName.startsWith");
                }
                JsString prefix = text(ns) + u".";
                if (call_name.rfind(prefix, 0) == 0) {
                    call_name.erase(0, prefix.size());
                    break;
                }
            }
            if (from_override && jsv::truthy(from_namespace)) {
                JsString prefix = text(from_namespace) + u".";
                if (call_name.rfind(prefix, 0) == 0) call_name.erase(0, prefix.size());
            }
            Object kwargs;
            if (jsv::truthy(args))
                for (const auto& [key, val] : jsv::entries(args)) {
                    if (key == u"from" || key == u"temp") continue;
                    if (key == u"_skip" && !jsv::strict_equals(val, Value(true))) continue;
                    Value kind = field(val, u"kind");
                    jsv::set_plain(kwargs, key,
                                   jsv::is_object_like(val) && jsv::truthy(kind) && !jsv::strict_equals(kind, u"temp")
                                       ? field(val, u"name")
                                       : val);
                }
            Value specs = fallback(field(effect_def, u"globals"), Value(Object{}));
            Value schema = jsv::truthy(effect_def) ? Value(Object{}) : specs_for(registry.getOp(JsText(op_name)));
            if (jsv::truthy(step_override))
                for (const auto& [key, val] : jsv::entries(step_override)) {
                    if (!key.empty() && key[0] == u'_')
                        jsv::set_plain(kwargs, key, val);
                    else if (!jsv::truthy(effect_def) || !field(specs, key).is_undefined())
                        jsv::set_plain(kwargs, key, val);
                }
            if (kwargs.has(u"volumeSize") &&
                jsv::strict_equals(field(field(field(specs, u"volumeSize"), u"ui"), u"control"), Value(false)))
                kwargs.erase(u"volumeSize");
            Object call;
            call.set(u"name", Value(call_name));
            call.set(u"kwargs", Value(kwargs));
            call.set(u"args", Value(Array{}));
            Value arg_sources = field(step, u"argSources");
            if (jsv::truthy(arg_sources)) call.set(u"argSources", arg_sources);
            UnparseOptions call_options = plan_options;
            call_options.specs = specs;
            call_options.schema_specs = schema;
            call_options.indent = Value(current.empty() ? 0 : in_sub ? 4 : 2);
            JsString code = unparse_call(Value(call), call_options);
            if (from_override && jsv::truthy(from_namespace))
                code = u"from(" + text(from_namespace) + u", " + code + u")";
            add(code);
            ++global_index;
        }
        if (!current.empty()) chains.push_back(std::move(current));
        std::vector<JsString> chunks;
        for (const auto& chunk : chains) chunks.push_back(join_chain(chunk));
        JsString line = join_text(chunks, u"\n\n");
        Value last = steps.back();
        bool ends_write = jsv::truthy(field(last, u"builtin")) && jsv::strict_equals(field(last, u"op"), u"_write");
        bool ends_write3d = jsv::truthy(field(last, u"builtin")) && jsv::strict_equals(field(last, u"op"), u"_write3d");
        Value write = jsv::get(plan, u"write");
        if (jsv::truthy(write) && !ends_write)
            line += u"\n  .write(" + text(write.is_string() ? write : jsv::get(write, u"name")) + u")";
        Value write3d = jsv::get(plan, u"write3d");
        if (jsv::truthy(write3d) && !ends_write3d)
            line += u"\n  .write3d(" + text(name_or_self(field(write3d, u"tex3d"))) + u", " +
                    text(name_or_self(field(write3d, u"geo"))) + u")";
        lines.push_back(line);
        if (static_cast<double>(pi + 1) < plan_count) lines.emplace_back();
    }
    // Emit the let declarations written after the last plan
    if (plan_count > 0) emit_vars(plan_count);
    Value render = jsv::get(compiled, u"render");
    if (jsv::truthy(render)) {
        lines.emplace_back();
        lines.push_back(u"render(" + text(render) + u")");
    }
    Value trailing = jsv::get(compiled, u"trailingComments");
    if (jsv::truthy(trailing) && jsv::to_number(jsv::member(trailing, u"length")) > 0)
        for (const auto& c : jsv::iterate(trailing, u"compiled.trailingComments"))
            lines.push_back(c.is_null() || c.is_undefined() ? JsString() : text(c));
    return join_text(lines, u"\n");
}
JsString apply_parameter_updates(const JsString& dsl, const Value& compiled, const Value& updates,
                                 const EffectRegistry& registry) {
    if (!jsv::truthy(compiled) || !jsv::truthy(field(compiled, u"plans"))) return dsl;
    auto is_line = [](char16_t c) { return c == u'\n' || c == u'\r' || c == u'\u2028' || c == u'\u2029'; };
    auto is_space = [&](char16_t c) {
        return c == u' ' || c == u'\t' || c == u'\v' || c == u'\f' || is_line(c) || c == u'\u00a0' || c == u'\ufeff' ||
               c == u'\u1680' || (c >= u'\u2000' && c <= u'\u200a') || c == u'\u202f' || c == u'\u205f' ||
               c == u'\u3000';
    };
    Value source = compiled.is_object() ? Value(compiled.as_object()) : compiled;
    for (size_t start = 0; start < dsl.size();) {
        bool match = dsl.size() >= start + 6 && dsl.substr(start, 6) == u"search";
        if (match) {
            size_t p = start + 6, ws = p;
            while (p < dsl.size() && is_space(dsl[p])) ++p;
            if (p > ws && p < dsl.size() && !is_space(dsl[p])) {
                size_t end = p + 1;
                while (end < dsl.size() && !is_line(dsl[end])) ++end;
                JsString list = dsl.substr(p, end - p);
                Array namespaces;
                size_t begin = 0;
                for (size_t i = 0; i < list.size();) {
                    size_t q = i;
                    while (q < list.size() && is_space(list[q])) ++q;
                    if (q < list.size() && list[q] == u',') {
                        namespaces.emplace_back(list.substr(begin, i - begin));
                        i = q + 1;
                        while (i < list.size() && is_space(list[i])) ++i;
                        begin = i;
                    } else
                        ++i;
                }
                namespaces.emplace_back(list.substr(begin));
                if (source.is_object()) source.as_object().set(u"searchNamespaces", Value(std::move(namespaces)));
                break;
            }
        }
        while (start < dsl.size() && !is_line(dsl[start])) ++start;
        if (start < dsl.size()) ++start;
    }
    return unparse(source, updates, UnparseOptions{}, registry);
}
} // namespace libnoisemaker
