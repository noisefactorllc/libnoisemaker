#include "core/edit/transform.h"
#include "core/edit/jsv.h"
#include "core/js/js_unicode.h"
#include "core/value/js_number.h"
#include "core/value/json.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <optional>

namespace libnoisemaker {
namespace {
Value prop(const Value& value, const JsString& name) { return jsv::get_opt(value, name); }
Value object(std::initializer_list<std::pair<JsString, Value>> fields) {
    Object out;
    for (const auto& [key, value] : fields) jsv::set_plain(out, key, value);
    return Value(std::move(out));
}
Value failure(const JsString& message) { return object({{u"success", false}, {u"error", message}}); }
bool is_builtin_op(const Value& op) { return op.is_string() && op.as_string().starts_with(u"_"); }
Value builtin_replacement_error(const Value& op) {
    return failure(u"Cannot replace builtin '" + op.as_string() + u"': it is a structural chain node, not an effect.");
}
Value or_value(const Value& value, const Value& fallback) { return jsv::truthy(value) ? value : fallback; }
Value object_or_empty(const Value& value) { return jsv::is_object_like(value) ? value : Value(Object{}); }
JsString string(const Value& value) { return jsv::to_string(value); }
// String(value) for a message, whatever the value.
JsString format_value(const Value& value) {
    try {
        return string(value);
    } catch (const JsError&) {
        return utf8_to_js(json::stringify(value));
    }
}
// The value's own member, or none.
std::optional<Value> own(const Value& value, const JsString& key) {
    if (value.is_object()) {
        const Value* found = value.as_object().find(key);
        return found ? std::optional<Value>(*found) : std::nullopt;
    }
    for (const auto& [name, item] : jsv::entries(value)) if (name == key) return item;
    return std::nullopt;
}
JsString type_of(const Value& value) {
    switch (value.kind()) {
    case Value::Kind::Undefined: return u"undefined";
    case Value::Kind::Null: return u"object";
    case Value::Kind::Bool: return u"boolean";
    case Value::Kind::Number: return u"number";
    case Value::Kind::String: return u"string";
    case Value::Kind::Array: case Value::Kind::Object: case Value::Kind::Float32Array: return u"object";
    case Value::Kind::Function: return u"function";
    }
    return u"undefined";
}
// The reference deepClone clones every own member, including the
// non-enumerable statement-order fields (`planOrder` on the compiled program,
// each plan's hidden `source`), so a replaced program keeps its let
// declaration order. The unparser matches plans by a fingerprint that
// includes the hidden members, and the reference's WeakMap lets shared plan
// references stay shared, which this port's fingerprint matching does not
// need.
Value deep_clone(const Value& source) {
    if (source.is_array()) {
        Array copy;
        for (const auto& item : source.as_array()) copy.push_back(deep_clone(item));
        return Value(std::move(copy));
    }
    if (source.is_object()) {
        Object copy;
        for (const auto& key : source.as_object().keys()) copy.set(key, deep_clone(*source.as_object().find(key)));
        for (const auto& key : source.as_object().hidden_keys())
            if (const Value* value = source.as_object().find(key)) copy.define_hidden(key, deep_clone(*value));
        return Value(std::move(copy));
    }
    return source;
}
Value registry_summary(const EffectRegistry& registry) { return registry.dumpSummaryValue(); }
Value ops(const EffectRegistry& registry) { return prop(registry_summary(registry), u"ops"); }
Value aliases(const EffectRegistry& registry, const Value& name) {
    return registry.paramAliasesValue(JsText(jsv::to_property_key(name)));
}
Value op_spec(const EffectRegistry& registry, const JsString& name) {
    return own(ops(registry), name).value_or(Value());
}
Value effect_instance(const EffectRegistry& registry, const Value& name) {
    return name.is_string() && registry.hasEffect(JsText(name.as_string()))
        ? registry.getEffectValue(name.as_string()) : Value::null();
}
Value search_order(const Value& options, const Value& compiled) {
    for (const Value& order : {prop(options, u"searchOrder"), prop(compiled, u"searchNamespaces")})
        if (order.is_array()) return order;
    return Value(Array{});
}
// `shaders 1`, `shaders 1.x` and `shaders 1.x.y`, where starter effects are
// restricted to starter positions.
bool legacy_program(const Value& compiled) {
    const Value shaders = prop(compiled, u"shaders");
    if (shaders.is_number()) return shaders.as_number() == 1;
    if (!shaders.is_string() || shaders.as_string().empty() || shaders.as_string()[0] != u'1') return false;
    const JsString& text = shaders.as_string();
    size_t at = 1;
    for (int part = 0; part < 2 && at < text.size(); ++part) {
        if (text[at] != u'.') return false;
        const size_t start = ++at;
        while (at < text.size() && text[at] >= u'0' && text[at] <= u'9') ++at;
        if (at == start || (text[start] == u'0' && at > start + 1)) return false;
    }
    return at == text.size();
}
bool starter(const EffectRegistry& registry, const Value& name) {
    return name.is_string() && registry.isStarterOp(JsText(name.as_string()));
}
bool check_starter(const EffectRegistry& registry, const Value& name, const Value& order) {
    if (!name.is_string() || name.as_string().empty()) return false;
    if (starter(registry, name)) return true;
    if (name.as_string().find(u'.') != JsString::npos) return false;
    for (const auto& ns : order.as_array())
        if (ns.is_string() && starter(registry, Value(ns.as_string() + u"." + name.as_string()))) return true;
    return false;
}
Value effect_spec(const EffectRegistry& registry, const JsString& name, const Value& order) {
    Value direct = op_spec(registry, name);
    if (!direct.is_undefined()) return direct;
    if (name.find(u'.') == JsString::npos)
        for (const auto& ns : order.as_array()) {
            if (!ns.is_string()) continue;
            Value spec = op_spec(registry, ns.as_string() + u"." + name);
            if (!spec.is_undefined()) return spec;
        }
    return Value::null();
}
struct Location { size_t plan, chain; Value step; };
std::optional<Location> locate(const Value& compiled, const Value& step_index) {
    const Value plans = prop(compiled, u"plans");
    for (size_t pi = 0; pi < plans.as_array().size(); ++pi) {
        const Value chain = prop(plans.as_array()[pi], u"chain");
        if (!chain.is_array()) continue;
        for (size_t ci = 0; ci < chain.as_array().size(); ++ci) {
            const Value& step = chain.as_array()[ci];
            if (!jsv::is_object_like(step)) continue;
            if (!jsv::truthy(prop(step, u"builtin")) && jsv::strict_equals(prop(step, u"temp"), step_index))
                return Location{pi, ci, step};
        }
    }
    return {};
}
bool starter_position(const Location& loc, const EffectRegistry& registry, const Value& order) {
    bool current_is_starter = check_starter(registry, prop(loc.step, u"op"), order);
    return loc.chain == 0 || (current_is_starter &&
                              (prop(loc.step, u"from").is_undefined() || prop(loc.step, u"from").is_null()));
}
bool in_set(const Array& values, const Value& target) {
    return std::any_of(values.begin(), values.end(), [&](const Value& item) { return jsv::same_value_zero(item, target); });
}
void add_set(Array& values, Value value) { if (!in_set(values, value)) values.push_back(std::move(value)); }
bool finite_numbers(const Value& value, size_t least, size_t most) {
    return value.is_array() && value.as_array().size() >= least && value.as_array().size() <= most &&
        std::all_of(value.as_array().begin(), value.as_array().end(), jsv::is_finite_number);
}
bool hex_color(const Value& value) {
    if (!value.is_string()) return false;
    const JsString& text = value.as_string();
    if (text.size() != 4 && text.size() != 5 && text.size() != 7 && text.size() != 9) return false;
    return text[0] == u'#' && std::all_of(text.begin() + 1, text.end(), [](char16_t c) {
        return (c >= u'0' && c <= u'9') || (c >= u'a' && c <= u'f') || (c >= u'A' && c <= u'F');
    });
}
bool type_matches(const Value& value, const Value& declared) {
    if (value.is_null() || value.is_undefined() || !declared.is_string()) return true;
    const JsString& t = declared.as_string();
    if (t == u"float" || t == u"number") return jsv::is_finite_number(value);
    if (t == u"int") return jsv::is_finite_number(value) && std::trunc(value.as_number()) == value.as_number();
    if (t == u"vec2") return finite_numbers(value, 2, 2);
    if (t == u"vec3") return finite_numbers(value, 3, 3);
    if (t == u"vec4") return finite_numbers(value, 4, 4);
    if (t == u"color") return hex_color(value) || finite_numbers(value, 3, 4);
    if (t == u"bool" || t == u"boolean") return value.is_bool();
    if (t == u"surface" || t == u"tex") return value.is_string();
    return true;
}
Value canonical(const Value& map, const JsString& key) { return own(map, key).value_or(Value(key)); }
Value topology(const Value& instance) {
    if (!jsv::truthy(instance)) return {};
    Array textures, inputs;
    Value tex = prop(instance, u"textures");
    if (jsv::truthy(tex)) for (const auto& key : jsv::keys(tex)) textures.emplace_back(key);
    for (const auto& pass : jsv::iterate_anon(or_value(prop(instance, u"passes"), Value(Array{})))) {
        for (const auto& value : jsv::values(or_value(prop(pass, u"inputs"), Value(Object{}))))
            if (value.is_string()) add_set(inputs, value);
    }
    return object({{u"internalTextures", textures}, {u"passInputs", inputs}});
}
Value passes_and_outputs(const Value& instance) {
    if (!jsv::truthy(instance)) return {};
    Value raw = or_value(jsv::get(instance, u"passes"), Value(Array{}));
    if (!raw.is_array()) throw jsv::not_a_function(u"(instance.passes || []).map");
    Array passes;
    for (const auto& pass : raw.as_array()) {
        Object inputs, outputs;
        jsv::spread_into(inputs, prop(pass, u"inputs"));
        jsv::spread_into(outputs, prop(pass, u"outputs"));
        passes.push_back(object({{u"name", prop(pass, u"name")}, {u"program", prop(pass, u"program")},
                                 {u"inputs", inputs}, {u"outputs", outputs}, {u"drawBuffers", prop(pass, u"drawBuffers")}}));
    }
    Value geo = prop(instance, u"outputGeo"), tex3d = prop(instance, u"outputTex3d");
    return object({{u"passes", passes}, {u"outputs", object({{u"geo", geo.is_undefined() ? Value::null() : geo},
                                                                    {u"tex3d", tex3d.is_undefined() ? Value::null() : tex3d}})}});
}
Value backend_support(const Value& instance, const Value& name, const Value& manifest) {
    if (!jsv::truthy(manifest) || !jsv::truthy(instance) || !jsv::truthy(prop(instance, u"passes"))) return {};
    const JsString resolved = name.is_string() ? name.as_string() : JsString();
    Value ns = or_value(prop(instance, u"namespace"), Value(resolved.substr(0, resolved.find(u'.'))));
    auto last_dot = resolved.rfind(u'.');
    Value last(resolved.substr(last_dot == JsString::npos ? 0 : last_dot + 1));
    Value entry = Value::null();
    for (const Value& candidate : {prop(instance, u"name"), prop(instance, u"func"), last}) {
        if (!jsv::truthy(candidate)) continue;
        Value found = own(manifest, string(ns) + u"/" + string(candidate)).value_or(Value());
        if (jsv::truthy(found)) { entry = found; break; }
    }
    if (!jsv::truthy(entry)) return object({{u"webgl2", false}, {u"webgpu", false}});
    Value raw = prop(instance, u"passes");
    if (!raw.is_array()) throw jsv::not_a_function(u"instance.passes.map");
    Array programs;
    for (const auto& pass : raw.as_array()) if (jsv::truthy(prop(pass, u"program"))) programs.push_back(prop(pass, u"program"));
    auto cover = [&](const Value& table) -> Value {
        if (!jsv::truthy(table)) return Value(false);
        if (programs.empty()) return {};
        size_t hits = 0;
        for (const auto& p : programs) if (own(table, jsv::to_property_key(p))) ++hits;
        if (!hits) return Value(false);
        return hits == programs.size() ? Value(true) : Value(u"partial");
    };
    return object({{u"webgl2", cover(prop(entry, u"glsl"))}, {u"webgpu", cover(prop(entry, u"wgsl"))}});
}
double js_round(double n) {
    double result=std::floor(n+0.5);
    return result==0&&std::signbit(n)?-0.0:result;
}
}

Value list_steps(const Value& compiled, const Value& options, const EffectRegistry& registry) {
    const Value plans = prop(compiled, u"plans");
    if (!plans.is_array()) return Value(Array{});
    const Value order = search_order(object_or_empty(options), compiled);
    const bool inline_starters = !legacy_program(compiled);
    Array result;
    for (size_t pi = 0; pi < plans.as_array().size(); ++pi) {
        const Value chain = prop(plans.as_array()[pi], u"chain");
        if (!chain.is_array()) continue;
        for (size_t ci = 0; ci < chain.as_array().size(); ++ci) {
            const Value& step = chain.as_array()[ci];
            if (!jsv::is_object_like(step)) continue;
            Value op = prop(step, u"op");
            bool builtin = is_builtin_op(op);
            bool is_starter = check_starter(registry, op, order);
            bool position = ci == 0 || (is_starter && (prop(step, u"from").is_null() || prop(step, u"from").is_undefined()));
            result.push_back(object({{u"stepIndex", prop(step, u"temp")}, {u"planIndex", static_cast<double>(pi)},
                                     {u"chainIndex", static_cast<double>(ci)}, {u"effectName", op},
                                     {u"kind", builtin ? u"builtin" : u"effect"},
                                     {u"isStarter", is_starter}, {u"isStarterPosition", position},
                                     {u"canReplaceWithStarter", !builtin && (position || inline_starters)},
                                     {u"canReplaceWithNonStarter", !builtin && !position},
                                     {u"args", or_value(prop(step, u"args"), Value(Object{}))}}));
        }
    }
    return Value(result);
}

Value predict_replacement(const Value& resolved_name, const Value& spec, const Value& new_args,
                          const Value& old_instance, const Value& options_source, const EffectRegistry& registry) {
    const Value options = object_or_empty(options_source);
    const JsString label = format_value(resolved_name);
    Value instance = effect_instance(registry, resolved_name);
    Value available;
    Array issues;
    if (jsv::truthy(instance)) available = Value(true);
    else if (!jsv::keys(prop(registry_summary(registry), u"effectKeys")).empty()) {
        available = Value(false);
        issues.push_back(object({{u"dimension", u"shader-availability"},
                                 {u"message", u"No registered effect definition for '" + label + u"'"}}));
    }

    Value alias_map = resolved_name.is_string() ? aliases(registry, resolved_name) : Value(Object{});
    Array accepted;
    for (const auto& def : jsv::iterate_anon(or_value(prop(spec, u"args"), Value(Array{})))) {
        Value name = prop(def, u"name");
        if (jsv::truthy(name)) add_set(accepted, name);
    }
    Value globals = prop(instance, u"globals");
    if (jsv::truthy(globals)) for (const auto& key : jsv::keys(globals)) add_set(accepted, Value(key));
    for (const auto& key : jsv::keys(alias_map)) add_set(accepted, Value(key));
    for (const auto& value : jsv::values(alias_map)) add_set(accepted, value);

    const Value provided = object_or_empty(new_args);
    Array provided_canonical, unknown;
    for (const auto& key : jsv::keys(provided)) {
        Value c = canonical(alias_map, key);
        add_set(provided_canonical, c);
        if (!in_set(accepted, c)) unknown.emplace_back(key);
    }
    std::vector<std::pair<Value, Value>> defs;
    auto map_set = [&](Value name, Value def) {
        for (auto& item : defs) if (jsv::same_value_zero(item.first, name)) { item.second = std::move(def); return; }
        defs.emplace_back(std::move(name), std::move(def));
    };
    for (const auto& def : jsv::iterate_anon(or_value(prop(spec, u"args"), Value(Array{})))) map_set(jsv::get(def, u"name"), def);
    if (jsv::truthy(globals)) for (const auto& [key, def] : jsv::entries(globals)) {
        Value name(key);
        bool known = std::any_of(defs.begin(), defs.end(), [&](const auto& item) { return jsv::same_value_zero(item.first, name); });
        if (!known) map_set(name, def);
    }
    Array missing;
    for (const auto& [name, def] : defs) if (prop(def, u"default").is_undefined() && !in_set(provided_canonical, name)) missing.push_back(name);
    if (!unknown.empty())
        issues.push_back(object({{u"dimension", u"arguments"},
                                 {u"message", u"Unknown argument(s) for '" + label + u"': " + jsv::join(unknown, u", ")}}));

    Array types, ranges;
    for (const auto& [key, value] : jsv::entries(provided)) {
        Value c = canonical(alias_map, key), def;
        for (const auto& entry : defs) if (jsv::same_value_zero(entry.first, c)) { def = entry.second; break; }
        if (!jsv::truthy(def)) continue;
        Value expected = jsv::get(def, u"type");
        if (!type_matches(value, expected))
            types.push_back(object({{u"arg", key}, {u"expected", expected}, {u"actual", type_of(value)}}));
        if (jsv::is_finite_number(value)) {
            Value min = prop(def, u"min"), max = prop(def, u"max");
            if (!min.is_undefined() && value.as_number() < jsv::to_number(min))
                ranges.push_back(object({{u"arg", c}, {u"value", value}, {u"min", min}, {u"max", max}}));
            if (!max.is_undefined() && value.as_number() > jsv::to_number(max))
                ranges.push_back(object({{u"arg", c}, {u"value", value}, {u"min", min}, {u"max", max}}));
        }
        Value choices = prop(def, u"choices");
        if (jsv::truthy(choices) && jsv::is_finite_number(value)) {
            Array allowed = jsv::values(choices);
            if (!in_set(allowed, value)) ranges.push_back(object({{u"arg", c}, {u"value", value}, {u"choices", allowed}}));
        }
    }
    if (!types.empty()) {
        JsString msg;
        for (const auto& item : types) {
            if (!msg.empty()) msg += u"; ";
            msg += u"Argument '" + string(prop(item, u"arg")) + u"' for '" + label + u"' expects " +
                   format_value(prop(item, u"expected")) + u", got " + string(prop(item, u"actual"));
        }
        issues.push_back(object({{u"dimension", u"types"}, {u"message", msg}}));
    }
    if (!ranges.empty()) {
        JsString msg;
        for (const auto& item : ranges) {
            if (!msg.empty()) msg += u"; ";
            Value choices = prop(item, u"choices");
            if (jsv::truthy(choices)) {
                for (Value& choice : choices.as_array()) choice = Value(format_value(choice));
                msg += u"Argument '" + string(prop(item, u"arg")) + u"' for '" + label + u"' value " +
                       string(prop(item, u"value")) + u" is not one of " + jsv::join(choices.as_array(), u", ");
            } else
                msg += u"Argument '" + string(prop(item, u"arg")) + u"' for '" + label + u"' value " +
                       string(prop(item, u"value")) + u" outside range [" + string(prop(item, u"min")) + u", " +
                       string(prop(item, u"max")) + u"]";
        }
        issues.push_back(object({{u"dimension", u"ranges"}, {u"message", msg}}));
    }
    Value passes = passes_and_outputs(instance);
    Value sampler = topology(instance);
    if (jsv::truthy(sampler) && jsv::truthy(old_instance)) {
        Value before = topology(old_instance);
        if (jsv::truthy(before)) sampler.as_object().set(u"changedFrom", object({{u"internalTextures", prop(before, u"internalTextures")},
                                                                                     {u"passInputs", prop(before, u"passInputs")}}));
    }
    Value backend = backend_support(instance, resolved_name, jsv::get(options, u"manifest"));
    return object({{u"effect", resolved_name}, {u"available", available},
                   {u"arguments", object({{u"unknown", unknown}, {u"missing", missing}})},
                   {u"types", types}, {u"ranges", ranges}, {u"passes", passes}, {u"outputs", Value()},
                   {u"samplerTopology", sampler}, {u"backendSupport", backend}, {u"issues", issues}});
}

Value replace_effect(const Value& compiled, const Value& step_index, const Value& new_effect_name,
                     const Value& new_args, const Value& options_source, const EffectRegistry& registry) {
    if (!prop(compiled, u"plans").is_array()) return failure(u"Invalid compiled program: missing plans");
    if (!new_effect_name.is_string() ||
        std::all_of(new_effect_name.as_string().begin(), new_effect_name.as_string().end(),
                    [](char16_t c) { return js::isWhiteSpace(c) || js::isLineTerminator(c); }))
        return failure(u"Invalid replacement effect name: expected a non-empty string");
    const JsString& name = new_effect_name.as_string();
    const Value options = object_or_empty(options_source);
    const Value order = search_order(options, compiled);
    auto location = locate(compiled, step_index);
    if (!location) return failure(u"Step with index " + format_value(step_index) + u" not found");
    Value old_name = prop(location->step, u"op");
    if (is_builtin_op(old_name)) return builtin_replacement_error(old_name);
    bool position = starter_position(*location, registry, order);
    bool new_is_starter = check_starter(registry, new_effect_name, order);
    Value spec = effect_spec(registry, name, order);
    if (!jsv::truthy(spec)) return failure(u"Effect '" + name + u"' not found");
    if (position && !new_is_starter)
        return failure(u"Cannot replace starter effect '" + format_value(old_name) + u"' with non-starter effect '" + name +
                       u"'. The first effect in a chain must be a starting effect.");
    const bool inline_starter = !position && new_is_starter;
    if (inline_starter && legacy_program(compiled))
        return failure(u"Cannot replace non-starter effect '" + format_value(old_name) + u"' with starter effect '" + name +
                       u"'. Starting effects can only appear at the beginning of a chain.");

    // The namespaced name, before the arguments, so that parameter aliases
    // resolve against the target effect.
    JsString resolved = name, ns;
    const size_t dot = name.find(u'.');
    if (dot != JsString::npos) {
        ns = name.substr(0, dot);
        if (op_spec(registry, name).is_undefined()) return failure(u"Effect '" + name + u"' not found");
    } else {
        for (const auto& prefix : order.as_array()) {
            if (!prefix.is_string()) continue;
            const JsString candidate = prefix.as_string() + u"." + name;
            if (!op_spec(registry, candidate).is_undefined()) { resolved = candidate; ns = prefix.as_string(); break; }
        }
        // A bare op that is registered as such stays as it is.
        if (ns.empty() && op_spec(registry, name).is_undefined()) {
            for (const auto& candidate : jsv::keys(ops(registry))) {
                if (candidate.ends_with(u"." + name)) {
                    resolved = candidate; ns = candidate.substr(0, candidate.find(u'.')); break;
                }
            }
        }
    }
    Value prediction = predict_replacement(Value(resolved), spec, new_args, effect_instance(registry, old_name), options, registry);
    const Value issues = prop(prediction, u"issues");
    if (jsv::strict_equals(prop(options, u"preflight"), Value(true)) && !issues.as_array().empty()) {
        Array messages;
        for (const auto& item : issues.as_array()) messages.push_back(prop(item, u"message"));
        return object({{u"success", false}, {u"error", u"Replacement preflight failed: " + jsv::join(messages, u"; ")}, {u"prediction", prediction}});
    }

    Value program = deep_clone(compiled);
    const Array spec_args = jsv::iterate(or_value(prop(spec, u"args"), Value(Array{})), u"specArgs");
    Object final_args;
    for (const auto& def : spec_args) {
        const Value def_name = prop(def, u"name"), default_value = prop(def, u"default");
        if (def_name.is_string() && !default_value.is_undefined()) final_args.set(def_name.as_string(), default_value);
    }
    // Aliases become their canonical names. An explicit canonical argument wins.
    const Value alias_map = aliases(registry, Value(resolved)), provided = object_or_empty(new_args);
    const auto rounded = [](const Value& value) {
        return value.is_number() && std::isfinite(value.as_number()) && std::floor(value.as_number()) != value.as_number()
            ? Value(js_round(value.as_number() * 1000.0) / 1000.0) : value;
    };
    for (const auto& [key, value] : jsv::entries(provided)) {
        const Value target = own(alias_map, key).value_or(Value());
        if (jsv::truthy(target) && !own(provided, string(target))) final_args.set(string(target), rounded(value));
    }
    for (const auto& [key, value] : jsv::entries(provided))
        if (!own(alias_map, key)) final_args.set(key, rounded(value));

    if (!ns.empty()) {
        const Value namespaces = prop(program, u"searchNamespaces");
        Array extended = namespaces.is_array() ? namespaces.as_array() : Array{};
        if (!in_set(extended, Value(ns))) {
            extended.push_back(Value(ns));
            program.as_object().set(u"searchNamespaces", Value(std::move(extended)));
        }
    }

    // The old step's AST, let call, random draws, inherited seeds and
    // occurrence do not describe the new effect.
    static constexpr const char16_t* kStale[] = {u"randomSources", u"inheritedSeeds", u"authoredSeeds", u"argSources",
        u"rawKwargs", u"sourceCall", u"sourceArgValues", u"sourcePositionalParams", u"letCall", u"letCallOp",
        u"letCallArgs", u"letCallKeys", u"letCallIdFromLet", u"letCallDrawOpFromLet", u"letSkips", u"pinnedSeeds",
        u"occurrence", u"keyName", u"inlineStarter", u"authoredInputs"};
    Value& target = program.as_object()[u"plans"].as_array()[location->plan].as_object()[u"chain"].as_array()[location->chain];
    if (!target.is_object()) return object({{u"success", true}, {u"program", program}, {u"prediction", prediction}});
    Object& step = target.as_object();
    for (const char16_t* key : kStale) step.erase(key);
    step.set(u"op", resolved);
    step.set(u"args", Value(std::move(final_args)));
    if (inline_starter) {
        step.set(u"inlineStarter", true);
        Array authored, inputs;
        for (const auto& key : jsv::keys(provided)) add_set(authored, canonical(alias_map, key));
        for (const auto& def : spec_args) {
            const Value type = prop(def, u"type");
            if (in_set(authored, prop(def, u"name")) && type.is_string() &&
                (type.as_string() == u"surface" || type.as_string() == u"volume" || type.as_string() == u"geometry"))
                inputs.push_back(prop(def, u"name"));
        }
        if (!inputs.empty()) step.set(u"authoredInputs", Value(std::move(inputs)));
    }
    step.set(u"namespace", ns.empty() ? Value::null() : object({{u"resolved", ns}}));
    return object({{u"success", true}, {u"program", program}, {u"prediction", prediction}});
}

Value get_compatible_replacements(const Value& compiled, const Value& step_index,
                                  const Value& options_source, const EffectRegistry& registry) {
    const Value options = object_or_empty(options_source);
    if (!prop(compiled, u"plans").is_array()) return failure(u"Invalid compiled program: missing plans");
    Value order = search_order(options, compiled);
    auto location = locate(compiled, step_index);
    if (!location) return failure(u"Step with index " + format_value(step_index) + u" not found");
    const Value op = prop(location->step, u"op");
    if (is_builtin_op(op)) return builtin_replacement_error(op);
    bool position = starter_position(*location, registry, order);
    Value old_instance = effect_instance(registry, prop(location->step, u"op"));
    Array starters, non_starters;
    Object predictions;
    for (const auto& [key, spec] : jsv::entries(ops(registry))) {
        Value name(key);
        bool is_starter = check_starter(registry, name, order);
        Value prediction = predict_replacement(name, spec, Value(Object{}), old_instance, options, registry);
        jsv::set_plain(predictions, key, prediction);
        (is_starter ? starters : non_starters).push_back(name);
    }
    // A starter may also stand in a filter position, except under `shaders 1`.
    Array compatible = position ? starters : non_starters, incompatible = position ? non_starters : starters;
    if (!position && !legacy_program(compiled)) {
        compatible.insert(compatible.end(), starters.begin(), starters.end());
        incompatible.clear();
    }
    if (!jsv::strict_equals(prop(options, u"preflight"), Value(true)))
        return object({{u"success", true}, {u"compatible", compatible}, {u"incompatible", incompatible}, {u"predictions", predictions}});
    Array kept, blocked;
    for (const auto& name : compatible) {
        const Value issues = prop(prop(Value(predictions), name.as_string()), u"issues");
        if (issues.as_array().empty()) kept.push_back(name);
        else blocked.push_back(object({{u"effect", name}, {u"issues", issues}}));
    }
    return object({{u"success", true}, {u"compatible", kept}, {u"incompatible", incompatible},
                   {u"blocked", blocked}, {u"predictions", predictions}});
}
} // namespace libnoisemaker
