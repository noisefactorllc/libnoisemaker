#include "core/edit/program_state/host.h"
#include "core/lang/discrete_int.h"
#include "core/lang/effect_registry.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <limits>

namespace libnoisemaker {
namespace {
Value field(const Value& value, const JsString& key) { return jsv::member(value, key); }
bool named(const std::vector<JsString>& names, const JsString& name) {
    return std::find(names.begin(), names.end(), name) != names.end();
}
// Text for any value, also for one whose conversion to text throws.
JsString format_value_safely(const Value& value) {
    try {
        return jsv::to_string(value);
    } catch (const JsError&) {
        return value.is_object() || value.is_array() ? utf8_to_js(json::stringify(value)) : JsString(u"[unformattable value]");
    }
}
void record(MockPipeline& pipeline, const JsString& name,
            const std::vector<std::pair<JsString, Value>>& args) {
    Object call;
    call.set(u"fn", Value(name));
    for (const auto& [key, value] : args) call.set(key, value);
    pipeline.calls.emplace_back(std::move(call));
}
MockPipeline& require_pipeline(std::optional<MockPipeline>& pipeline, const JsString& member) {
    if (!pipeline) throw JsError(u"TypeError", u"Cannot read properties of null (reading '" + member + u"')");
    return *pipeline;
}
}  // namespace

namespace {
bool js_space(char16_t ch) {
    return ch == u' ' || (ch >= u'\t' && ch <= u'\r') || ch == u'\u00a0' || ch == u'\u1680' ||
           (ch >= u'\u2000' && ch <= u'\u200a') || ch == u'\u2028' || ch == u'\u2029' ||
           ch == u'\u202f' || ch == u'\u205f' || ch == u'\u3000' || ch == u'\ufeff';
}
bool ascii_digit(char16_t ch) { return ch >= u'0' && ch <= u'9'; }
int radix_digit(char16_t ch) {
    if (ch >= u'0' && ch <= u'9') return ch - u'0';
    if (ch >= u'a' && ch <= u'z') return ch - u'a' + 10;
    if (ch >= u'A' && ch <= u'Z') return ch - u'A' + 10;
    return -1;
}
}  // namespace

double parse_js_float_value(const Value& value) {
    if (value.is_number()) return value.as_number() == 0.0 ? 0.0 : value.as_number();
    const JsString text = jsv::to_string(value);
    std::size_t start = 0;
    while (start < text.size() && js_space(text[start])) ++start;
    std::size_t end = start;
    if (end < text.size() && (text[end] == u'+' || text[end] == u'-')) ++end;
    if (text.compare(end, 8, u"Infinity") == 0)
        return start < text.size() && text[start] == u'-' ? -std::numeric_limits<double>::infinity() : std::numeric_limits<double>::infinity();
    const std::size_t before = end;
    while (end < text.size() && ascii_digit(text[end])) ++end;
    bool digits = end > before;
    if (end < text.size() && text[end] == u'.') {
        ++end;
        const std::size_t after = end;
        while (end < text.size() && ascii_digit(text[end])) ++end;
        digits = digits || end > after;
    }
    if (!digits) return std::numeric_limits<double>::quiet_NaN();
    if (end < text.size() && (text[end] == u'e' || text[end] == u'E')) {
        std::size_t exponent = end + 1;
        if (exponent < text.size() && (text[exponent] == u'+' || text[exponent] == u'-')) ++exponent;
        const std::size_t exponent_start = exponent;
        while (exponent < text.size() && ascii_digit(text[exponent])) ++exponent;
        if (exponent > exponent_start) end = exponent;
    }
    return std::strtod(js_to_utf8(text.substr(start, end - start)).c_str(), nullptr);
}

double parse_js_int_value(const Value& value, int radix) {
    const JsString text = jsv::to_string(value);
    std::size_t start = 0;
    while (start < text.size() && js_space(text[start])) ++start;
    const bool negative = start < text.size() && text[start] == u'-';
    if (start < text.size() && (text[start] == u'+' || text[start] == u'-')) ++start;
    if ((radix == 0 || radix == 16) && start + 1 < text.size() && text[start] == u'0' &&
        (text[start + 1] == u'x' || text[start + 1] == u'X')) { radix = 16; start += 2; }
    if (radix == 0) radix = 10;
    std::size_t end = start;
    while (end < text.size() && radix_digit(text[end]) >= 0 && radix_digit(text[end]) < radix) ++end;
    if (end == start) return std::numeric_limits<double>::quiet_NaN();
    double magnitude = 0;
    if (radix == 10) magnitude = std::strtod(js_to_utf8(text.substr(start, end - start)).c_str(), nullptr);
    else for (std::size_t i = start; i < end; ++i) magnitude = magnitude * radix + radix_digit(text[i]);
    return negative ? -magnitude : magnitude;
}

double parse_float_safely(const Value& value) {
    if (value.is_number()) return value.as_number();
    try {
        return parse_js_float_value(value);
    } catch (const JsError&) {
        return std::numeric_limits<double>::quiet_NaN();
    }
}

std::optional<Array> parse_hex_rgb(const Value& value) {
    if (!value.is_string() || value.as_string().empty() || value.as_string()[0] != u'#') return std::nullopt;
    const JsString hex = value.as_string().substr(1);
    const bool digits = std::all_of(hex.begin(), hex.end(), [](char16_t ch) {
        const int digit = radix_digit(ch);
        return digit >= 0 && digit < 16;
    });
    const bool shorthand = hex.size() == 3 || hex.size() == 4;
    if (!digits || !(shorthand || hex.size() == 6 || hex.size() == 8)) return std::nullopt;
    Array rgb;
    for (std::size_t i = 0; i < 3; ++i) {
        const int high = radix_digit(hex[shorthand ? i : 2 * i]);
        const int low = shorthand ? high : radix_digit(hex[2 * i + 1]);
        rgb.emplace_back((high * 16 + low) / 255.0);
    }
    return rgb;
}

double discrete_int_input(const Value& value) {
    if (value.is_bool()) return value.as_bool() ? 1.0 : 0.0;
    if (value.is_number()) return value.as_number();
    if (value.is_string() && !std::all_of(value.as_string().begin(), value.as_string().end(), js_space)) return jsv::to_number(value);
    return std::numeric_limits<double>::quiet_NaN();
}

MockMethods MockMethods::from_names(const std::vector<JsString>& names) {
    return {named(names, u"broadcastChainScopedParam"), named(names, u"checkAsyncRegen"),
            named(names, u"recreateTextures"), named(names, u"collectDefaultUniforms"),
            named(names, u"setUniform"), named(names, u"markEdit"), named(names, u"stateIdOf")};
}

Value resolve_enum_value(const Value& path, const Value& enums) {
    if (path.is_undefined() || path.is_null()) return Value::null();
    if (path.is_number() || path.is_bool()) return path;
    if (!path.is_string()) return Value::null();
    const Value* node = &enums;
    const JsString& name = path.as_string();
    bool any = false;
    std::size_t start = 0;
    while (start <= name.size()) {
        const std::size_t stop = name.find(u'.', start);
        const JsString part = name.substr(start, stop == JsString::npos ? JsString::npos : stop - start);
        if (!part.empty()) {
            any = true;
            node = node->is_object() ? node->as_object().find(part) : nullptr;
            if (!node) return Value::null();
        }
        if (stop == JsString::npos) break;
        start = stop + 1;
    }
    if (!any) return Value::null();
    if (node->is_number() || node->is_bool()) return *node;
    const Value* resolved = node->is_object() ? node->as_object().find(u"value") : nullptr;
    return resolved && !resolved->is_undefined() ? *resolved : Value::null();
}

namespace {
void merge_enums(Object& target, const Value& source) {
    if (!source.is_object()) return;
    for (const auto& key : source.as_object().keys()) {
        if (key == u"__proto__" || key == u"constructor" || key == u"prototype") continue;
        const Value item = *source.as_object().find(key);
        const Value* existing = target.find(key);
        if (item.is_object() && existing && existing->is_object() && !item.as_object().has(u"type")) {
            Object child = existing->as_object();
            merge_enums(child, item);
            target.set(key, Value(child));
        } else {
            target.set(key, item);
        }
    }
}
}  // namespace

Value renderer_enum_tree(const EffectRegistry& registry, const std::vector<JsString>* effects) {
    Object combined = registry.enums().std().raw().as_object();
    const Value project = registry.enums().project().raw();
    if (!effects) {
        merge_enums(combined, project);
        return Value(std::move(combined));
    }
    // The registered choices of the named effects only.
    Object chosen;
    if (project.is_object()) {
        for (const auto& ns : project.as_object().keys()) {
            const Value funcs = *project.as_object().find(ns);
            if (!funcs.is_object()) continue;
            Object kept;
            for (const auto& func : funcs.as_object().keys()) {
                if (std::find(effects->begin(), effects->end(), ns + u"." + func) != effects->end()) {
                    kept.set(func, *funcs.as_object().find(func));
                }
            }
            if (!kept.keys().empty()) chosen.set(ns, Value(std::move(kept)));
        }
    }
    merge_enums(combined, Value(std::move(chosen)));
    return Value(std::move(combined));
}

Value convert_parameter_for_uniform(const Value& value, const Value& spec, const Value& enums) {
    if (!jsv::truthy(spec)) return value;
    const Value enum_spec = field(spec, u"enum");
    const Value enum_path = field(spec, u"enumPath");
    const Value type = field(spec, u"type");
    if ((jsv::truthy(enum_spec) || jsv::truthy(enum_path) || jsv::strict_equals(type, Value(u"member")))
        && value.is_string()) {
        Value resolved = resolve_enum_value(value, enums);
        if ((resolved.is_null() || resolved.is_undefined()) && (jsv::truthy(enum_spec) || jsv::truthy(enum_path))) {
            resolved = resolve_enum_value(Value(jsv::to_string(jsv::truthy(enum_spec) ? enum_spec : enum_path)
                                               + u'.' + value.as_string()), enums);
        }
        if (!resolved.is_null() && !resolved.is_undefined()) return resolved;
    }
    const JsString type_name = type.is_string() ? type.as_string() : JsString();
    if (type_name == u"boolean" || type_name == u"button") return Value(jsv::truthy(value));
    if (type_name == u"int") {
        const DiscreteIntResult coerced = coerceDiscreteInt(discrete_int_input(value), field(spec, u"min"), field(spec, u"max"));
        if (!coerced.ok) {
            throw JsError(u"RangeError",
                          u"Integer parameter must be a finite number with |round(value)| < 16777216 (got " +
                              format_value_safely(value) + u")");
        }
        return Value(coerced.value);
    }
    if (type_name == u"float") return Value(parse_float_safely(value));
    if (type_name == u"color") {
        if (value.is_array()) {
            Array rgb;
            for (const Value& component : value.as_array()) {
                if (rgb.size() == 3) break;
                rgb.emplace_back(parse_float_safely(component));
            }
            while (rgb.size() < 3) rgb.emplace_back(0);
            return Value(std::move(rgb));
        }
        if (value.is_string() && !value.as_string().empty() && value.as_string()[0] == u'#') {
            if (auto rgb = parse_hex_rgb(value)) return Value(std::move(*rgb));
            const Value fallback = field(spec, u"default");
            if (fallback.is_array() && fallback.as_array().size() >= 3) {
                Array rgb(fallback.as_array().begin(), fallback.as_array().begin() + 3);
                if (std::all_of(rgb.begin(), rgb.end(), jsv::is_finite_number)) return Value(std::move(rgb));
            }
            if (auto rgb = parse_hex_rgb(fallback)) return Value(std::move(*rgb));
            return Value(Array(3, Value(0)));
        }
    }
    if ((type_name == u"vec3" || type_name == u"vec4") && value.is_array()) {
        Array values;
        for (const Value& component : value.as_array()) {
            values.emplace_back(parse_float_safely(component));
        }
        return Value(std::move(values));
    }
    return value;
}

bool write_uniform_aliases(Value& pass, const JsString& param_name,
                           const Value& uniform_name, const Value& value) {
    if (!pass.is_object()) return false;
    const Value aliases = field(pass, u"uniformAliases");
    if (!aliases.is_object() || !jsv::is_object_like(field(pass, u"uniforms"))) return false;
    bool wrote = false;
    for (const auto& [shader_name, global_name] : jsv::entries(aliases)) {
        if (shader_name == u"__proto__" || shader_name == u"constructor" || shader_name == u"prototype") continue;
        if (!global_name.is_string() || global_name.as_string().empty()) continue;
        if (global_name.as_string() != param_name && !jsv::strict_equals(global_name, uniform_name)) continue;
        Value& uniforms = pass.as_object()[u"uniforms"];
        if (uniforms.is_object()) jsv::set_plain(uniforms.as_object(), shader_name, value);
        wrote = true;
    }
    return wrote;
}

Value MockHost::convert_parameter_for_uniform(const Value& value, const Value& spec) const {
    return convert == MockConvert::Passthrough ? value : libnoisemaker::convert_parameter_for_uniform(value, spec, enums);
}
std::vector<Value>* MockHost::graph_passes() {
    if (!pipeline || !pipeline->graph.is_object()) return nullptr;
    if (!pipeline->graph.as_object().has(u"passes")) return nullptr;
    Value& passes = pipeline->graph.as_object()[u"passes"];
    return passes.is_array() ? &passes.as_array() : nullptr;
}
const MockMethods* MockHost::method_presence() const { return pipeline ? &pipeline->methods : nullptr; }
void MockHost::broadcast_chain_scoped_param(std::size_t index, const JsString& uniform, const JsString& scoped) {
    auto& p = require_pipeline(pipeline, u"broadcastChainScopedParam");
    record(p, u"broadcastChainScopedParam", {{u"pass", Value(static_cast<double>(index))},
                                             {u"uniformName", Value(uniform)}, {u"scopedName", Value(scoped)}});
}
void MockHost::check_async_regen(const Value& node_id, const Value& effect_key, const Object& values) {
    auto& p = require_pipeline(pipeline, u"checkAsyncRegen");
    record(p, u"checkAsyncRegen", {{u"nodeId", node_id}, {u"effectKey", effect_key},
                                   {u"stepValues", Value(values)}});
}
Object MockHost::collect_default_uniforms() {
    auto& p = require_pipeline(pipeline, u"collectDefaultUniforms");
    record(p, u"collectDefaultUniforms", {});
    Object values;
    const Value passes = field(p.graph, u"passes");
    if (passes.is_array()) for (const Value& pass : passes.as_array()) {
        for (const auto& [key, value] : jsv::entries(field(pass, u"uniforms"))) values.set(key, value);
    }
    return values;
}
void MockHost::recreate_textures(const Object& uniforms) {
    auto& p = require_pipeline(pipeline, u"recreateTextures");
    record(p, u"recreateTextures", {{u"uniforms", Value(uniforms)}});
}
void MockHost::set_uniform(const JsString& name, const Value& value) {
    auto& p = require_pipeline(pipeline, u"setUniform");
    record(p, u"setUniform", {{u"name", Value(name)}, {u"value", value}});
}
void MockHost::mark_edit() {
    auto& p = require_pipeline(pipeline, u"markEdit");
    record(p, u"markEdit", {});
}
Value MockHost::state_id_of(const JsString& node_id) const {
    const Value passes = pipeline ? field(pipeline->graph, u"passes") : Value();
    if (passes.is_array()) for (const Value& pass : passes.as_array()) {
        if (!jsv::strict_equals(field(pass, u"nodeId"), Value(node_id))) continue;
        const Value state_id = field(pass, u"stateId");
        return state_id.is_undefined() || state_id.is_null() ? Value(node_id) : state_id;
    }
    return Value(node_id);
}
EffectRegistry* MockHost::legacy_registry(const JsString& version) {
    const auto edition = legacy_editions.find(version);
    return edition == legacy_editions.end() ? nullptr : edition->second.get();
}
std::vector<Value> MockHost::take_calls() {
    if (!pipeline) return {};
    std::vector<Value> calls = std::move(pipeline->calls);
    pipeline->calls.clear();
    return calls;
}

}  // namespace libnoisemaker
