#include "seeding.h"

#include "core/edit/jsv.h"
#include "draws.h"
#include "validator.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <functional>
#include <map>
#include <set>

namespace libnoisemaker::seeding {

namespace {

// Visit a node's enumerable children, leaving out its source location.
void eachChild(const Value& node, const std::function<void(const Value&)>& visit) {
    if (node.is_array()) {
        for (const Value& item : node.as_array()) visit(item);
    } else if (node.is_object()) {
        for (const JsString& key : node.as_object().keys()) {
            if (key != u"loc") visit(*node.as_object().find(key));
        }
    }
}

bool containsNode(const Value& root, std::size_t identity) {
    if (nodeIdentity(root) == identity) return true;
    bool found = false;
    eachChild(root, [&](const Value& child) { found = found || containsNode(child, identity); });
    return found;
}

bool isType(const Value& node, const char16_t* type) {
    const Value* value = node.is_object() ? node.as_object().find(u"type") : nullptr;
    return value && value->is_string() && value->as_string() == type;
}

void collectPartNames(const Value& node, const std::set<JsString>& partNames, std::set<JsString>& out) {
    if (isType(node, u"Ident")) {
        const JsString name = jsv::to_string(jsv::get_opt(node, u"name"));
        if (partNames.count(name)) {
            out.insert(name);
            return;
        }
    }
    eachChild(node, [&](const Value& child) { collectPartNames(child, partNames, out); });
}

using UseCounts = std::map<JsString, std::size_t>;

void countUses(const Value& node, const std::set<JsString>& partNames, UseCounts& counts) {
    if (isType(node, u"PartDecl")) return;
    if (isType(node, u"Use")) {
        // A random target can choose any of the parts it names.
        std::set<JsString> targets;
        collectPartNames(jsv::get_opt(node, u"target"), partNames, targets);
        for (const JsString& name : targets) ++counts[name];
    }
    eachChild(node, [&](const Value& child) { countUses(child, partNames, counts); });
}

} // namespace

std::optional<JsString> owningPart(const Value& compiled, std::size_t identity) {
    const Value parts = jsv::get_opt(compiled, u"parts");
    if (!parts.is_array()) return std::nullopt;
    for (const Value& part : parts.as_array()) {
        if (part.is_object() && containsNode(part, identity)) return jsv::to_string(jsv::get_opt(part, u"name"));
    }
    return std::nullopt;
}

std::size_t partInstanceCount(const Value& compiled, const JsString& partName) {
    const Value declared = jsv::get_opt(compiled, u"parts");
    if (!declared.is_array()) return 0;
    std::set<JsString> partNames;
    for (const Value& part : declared.as_array()) {
        const Value name = jsv::get_opt(part, u"name");
        if (name.is_string()) partNames.insert(name.as_string());
    }
    if (!partNames.count(partName)) return 0;

    UseCounts topCounts;
    const Value order = jsv::get_opt(compiled, u"planOrder");
    const Value plans = order.is_array() ? order : jsv::get_opt(compiled, u"plans");
    if (plans.is_array()) {
        for (const Value& plan : plans.as_array()) countUses(jsv::get_opt(plan, u"source"), partNames, topCounts);
    }
    // A name declared twice keeps the uses in its last body.
    std::map<JsString, UseCounts> partCounts;
    for (const Value& part : declared.as_array()) {
        const Value name = jsv::get_opt(part, u"name");
        if (!name.is_string()) continue;
        UseCounts counts;
        countUses(jsv::get_opt(part, u"body"), partNames, counts);
        partCounts.insert_or_assign(name.as_string(), std::move(counts));
    }

    std::map<JsString, std::size_t> known;
    std::set<JsString> visiting;
    const std::function<std::size_t(const JsString&)> countOf = [&](const JsString& name) -> std::size_t {
        if (const auto found = known.find(name); found != known.end()) return found->second;
        if (!visiting.insert(name).second) return 0;
        std::size_t total = topCounts.count(name) ? topCounts.at(name) : 0;
        for (const auto& [outer, inner] : partCounts) {
            const auto direct = inner.find(name);
            if (direct != inner.end()) total += direct->second * countOf(outer);
        }
        visiting.erase(name);
        known.emplace(name, total);
        return total;
    };
    return countOf(partName);
}

namespace {

// --------------------------------------------------------------- seed edits

// An object's own member, or undefined.
Value own(const Value& value, const JsString& key) {
    const Value* found = value.is_object() ? value.as_object().find(key) : nullptr;
    return found ? *found : Value();
}

const Value* child(const Value* value, const JsString& key) {
    return value && value->is_object() ? value->as_object().find(key) : nullptr;
}

JsString numberText(double number) { return jsv::to_string(Value(number)); }

// A step of the top-level chains, by its index among them.
struct StepPlace {
    std::size_t plan;
    std::size_t step;
};

std::optional<StepPlace> placeOf(const Value& compiled, double stepIndex) {
    const Value* plans = child(&compiled, u"plans");
    if (!plans || !plans->is_array()) return std::nullopt;
    double index = 0;
    for (std::size_t p = 0; p < plans->as_array().size(); ++p) {
        const Value* chain = child(&plans->as_array()[p], u"chain");
        if (!chain || !chain->is_array()) continue;
        for (std::size_t s = 0; s < chain->as_array().size(); ++s) {
            if (!jsv::is_object_like(chain->as_array()[s])) continue;
            if (index == stepIndex) return StepPlace{p, s};
            ++index;
        }
    }
    return std::nullopt;
}

const Value& stepOf(const Value& compiled, const StepPlace& place) {
    return child(&child(&compiled, u"plans")->as_array()[place.plan], u"chain")->as_array()[place.step];
}

// The index in the compiled `letBindingTable` of the random let that a name
// means: among those a let's own value saw, or those visible to the step.
std::optional<std::size_t> bindingFor(const Value& step, const JsString& name, const Value* scope) {
    const Value* index = child(scope ? scope : child(&step, u"letBindings"), name);
    if (!index || !index->is_number()) return std::nullopt;
    return static_cast<std::size_t>(index->as_number());
}

// A random call that a value depends on: its node, whether it has its own
// `seed:`, what it drew, and the part instance it is in.
struct RandomCall {
    std::optional<std::size_t> node;
    bool seeded = false;
    std::optional<std::uint32_t> draw;
    std::optional<JsString> useKey;
};

std::optional<JsString> useKeyOf(const Value* key) {
    return key && key->is_string() ? std::optional<JsString>(key->as_string()) : std::nullopt;
}

// The random calls written in a value, and those of the random lets it reads.
// `drawn` is the value as it was evaluated, beside the one as written.
void collectRandomCalls(const Value& compiled, const Value& step, const Value& written, const Value* drawn,
                        std::set<std::size_t>& seenLets, const Value* scope, const std::optional<JsString>& useKey,
                        std::vector<RandomCall>& out) {
    if (written.is_array()) {
        for (std::size_t i = 0; i < written.as_array().size(); ++i) {
            const Value* item = drawn && drawn->is_array() && i < drawn->as_array().size() ? &drawn->as_array()[i] : nullptr;
            collectRandomCalls(compiled, step, written.as_array()[i], item, seenLets, scope, useKey, out);
        }
        return;
    }
    if (!written.is_object()) return;
    const bool name = isType(written, u"Ident");
    const Value* letName = name ? child(&written, u"name") : child(drawn, u"_varRef");
    if (letName && letName->is_string()) {
        const auto binding = bindingFor(step, letName->as_string(), scope);
        const Value* table = child(&compiled, u"letBindingTable");
        if (binding && table && table->is_array() && *binding < table->as_array().size()
            && seenLets.insert(*binding).second) {
            const Value& let = table->as_array()[*binding];
            if (const Value* value = child(&let, u"written")) {
                collectRandomCalls(compiled, step, *value, child(&let, u"drawn"), seenLets, child(&let, u"scope"),
                                   useKeyOf(child(&let, u"useKey")), out);
            }
        }
    }
    if (name) return;
    if (isType(written, u"Random")) {
        const Value* seed = child(child(&written, u"kwargs"), u"seed");
        const Value* draw = child(drawn ? drawn : &written, u"_draw");
        out.push_back({nodeIdentity(written), seed && !seed->is_undefined(),
                       draw && draw->is_number() ? std::optional(static_cast<std::uint32_t>(draw->as_number())) : std::nullopt,
                       useKey});
    }
    for (const JsString& key : written.as_object().keys()) {
        if (key == u"loc" || key == u"_varRef") continue;
        collectRandomCalls(compiled, step, *written.as_object().find(key), child(drawn, key), seenLets, scope, useKey, out);
    }
}

Value identNode(const Value& name) {
    Object node;
    node.set(u"type", Value(u"Ident"));
    node.set(u"name", name);
    return Value(std::move(node));
}

std::vector<RandomCall> callsOf(const Value& compiled, const Value& step, const JsString& param) {
    std::vector<RandomCall> calls;
    std::set<std::size_t> seenLets;
    const std::optional<JsString> useKey = useKeyOf(child(&step, u"partUseKey"));
    const Value source = own(own(step, u"randomSources"), param);
    if (jsv::truthy(source)) {
        collectRandomCalls(compiled, step, source, &source, seenLets, nullptr, useKey, calls);
    } else if (const Value name = own(own(own(step, u"args"), param), u"_varRef"); jsv::truthy(name)) {
        collectRandomCalls(compiled, step, identNode(name), nullptr, seenLets, nullptr, useKey, calls);
    }
    return calls;
}

StepPlace requireStep(const Value& compiled, double stepIndex) {
    const auto place = placeOf(compiled, stepIndex);
    if (!place) throw JsError(u"RangeError", u"No step " + numberText(stepIndex));
    return *place;
}

void visitSteps(const Value* plans, const std::function<void(const Value&)>& visit) {
    if (!plans || !plans->is_array()) return;
    for (const Value& plan : plans->as_array()) {
        if (const Value* chain = child(&plan, u"chain"); chain && chain->is_array()) {
            for (const Value& step : chain->as_array()) {
                if (step.is_object()) visit(step);
            }
        }
        visitSteps(child(&plan, u"then"), visit);
        if (const Value* elif = child(&plan, u"elif"); elif && elif->is_array()) {
            for (const Value& branch : elif->as_array()) visitSteps(child(&branch, u"then"), visit);
        }
        visitSteps(child(&plan, u"else"), visit);
    }
}

// A random call or inherited seed written in a part body is shared by every
// instance of that part, counted through enclosing parts and branches.
bool sharedByUses(const Value& compiled, std::size_t node) {
    const auto part = owningPart(compiled, node);
    if (!part) return false;
    if (partInstanceCount(compiled, *part) > 1) return true;
    std::set<JsString> uses;
    visitSteps(child(&compiled, u"plans"), [&](const Value& step) {
        const JsString stepUse = useKeyOf(child(&step, u"partUseKey")).value_or(JsString());
        const Value* sourceCall = child(&step, u"sourceCall");
        if (sourceCall && nodeIdentity(*sourceCall) == node) uses.insert(stepUse);
        std::set<JsString> params;
        for (const char16_t* key : {u"randomSources", u"args"}) {
            const Value* list = child(&step, key);
            if (list && list->is_object()) {
                for (const JsString& param : list->as_object().keys()) params.insert(param);
            }
        }
        for (const JsString& param : params) {
            for (const RandomCall& call : callsOf(compiled, step, param)) {
                if (call.node == node) uses.insert(call.useKey.value_or(stepUse));
            }
        }
    });
    return uses.size() > 1;
}

// Change every copy of some nodes, wherever the compiled program holds them.
bool editNodes(Value& value, const std::function<bool(std::size_t, Object&)>& edit) {
    bool changed = false;
    if (value.is_array()) {
        for (Value& item : value.as_array()) changed = editNodes(item, edit) || changed;
    } else if (value.is_object()) {
        Object& object = value.as_object();
        if (const auto node = nodeIdentity(value)) changed = edit(*node, object);
        for (const auto& keys : {object.keys(), object.hidden_keys()}) {
            for (const JsString& key : keys) changed = editNodes(object[key], edit) || changed;
        }
    }
    return changed;
}

Value numberNode(double value) {
    Object node;
    node.set(u"type", Value(u"Number"));
    node.set(u"value", Value(value));
    return Value(std::move(node));
}

void setKwarg(Object& node, const JsString& key, Value value) {
    Object kwargs;
    if (const Value* current = node.find(u"kwargs")) jsv::spread_into(kwargs, *current);
    jsv::set_plain(kwargs, key, std::move(value));
    node.set(u"kwargs", Value(std::move(kwargs)));
}

void appendTo(Object& step, const JsString& list, const JsString& item) {
    Array items;
    if (const Value* current = step.find(list); current && current->is_array()) items = current->as_array();
    items.emplace_back(item);
    step.set(list, Value(std::move(items)));
}

JsError sharedDraw(const JsString& param) {
    return JsError(u"Error", u"'" + param + u"' draws in a part that is used more than once; pin it at the use instead");
}

// ------------------------------------------------------------ recompile key

bool isAutomation(const Value& value) {
    return isType(value, u"Oscillator") || isType(value, u"Midi") || isType(value, u"Audio");
}

// A value with its members in one order, without those that differ between two
// compiles of one program.
Value normalized(const Value& value, bool parserNode) {
    if (value.is_array()) {
        Array out;
        for (const Value& item : value.as_array()) out.push_back(normalized(item, parserNode));
        return Value(std::move(out));
    }
    if (!value.is_object()) return value;
    std::vector<JsString> keys = value.as_object().keys();
    std::sort(keys.begin(), keys.end());
    Object out;
    for (const JsString& key : keys) {
        if (key == u"loc" || key == u"_varRef") continue;
        out.set(key, normalized(*value.as_object().find(key), parserNode || key == u"_ast"));
    }
    return Value(std::move(out));
}

Value orNull(const Value& value) { return value.is_undefined() ? Value::null() : value; }

Value summarizeSteps(const Value& steps, const EffectLookup& getEffect) {
    Array out;
    if (!steps.is_array()) return Value(std::move(out));
    for (const Value& step : steps.as_array()) {
        if (!step.is_object()) continue;
        const Value args = own(step, u"args");
        Array automations, subchains, defines;
        std::vector<JsString> keys = args.is_object() ? args.as_object().keys() : std::vector<JsString>{};
        std::sort(keys.begin(), keys.end());
        for (const JsString& key : keys) {
            const Value& value = *args.as_object().find(key);
            // A vector with a bound component is an automation binding too.
            const bool bound = isAutomation(value) || (value.is_array()
                && std::any_of(value.as_array().begin(), value.as_array().end(), isAutomation));
            if (bound) automations.emplace_back(Array{Value(key), normalized(value, false)});
            else if (isType(value, u"subchain") && own(value, u"steps").is_array())
                subchains.emplace_back(Array{Value(key), summarizeSteps(own(value, u"steps"), getEffect)});
        }
        const bool builtin = jsv::truthy(own(step, u"builtin"));
        if (getEffect && !builtin) {
            const Value snapshot = own(step, u"namespace");
            Value ns = Value::null();
            for (const char16_t* key : {u"resolved", u"name", u"namespace"}) {
                const Value name = own(snapshot, key);
                if (name.is_undefined() || name.is_null()) continue;
                ns = name;
                break;
            }
            const Value globals = own(getEffect(own(step, u"op"), ns), u"globals");
            std::vector<JsString> names = globals.is_object() ? globals.as_object().keys() : std::vector<JsString>{};
            std::sort(names.begin(), names.end());
            for (const JsString& name : names) {
                const Value spec = own(globals, name);
                if (!jsv::truthy(own(spec, u"define"))) continue;
                const Value given = own(args, name);
                defines.emplace_back(Array{Value(name), normalized(given.is_undefined() ? own(spec, u"default") : given, false)});
            }
        }
        Object entry;
        entry.set(u"op", own(step, u"op"));
        entry.set(u"builtin", Value(builtin));
        entry.set(u"id", orNull(own(args, u"_id")));
        entry.set(u"skip", Value(jsv::strict_equals(own(args, u"_skip"), Value(true))));
        entry.set(u"defines", Value(std::move(defines)));
        entry.set(u"automations", Value(std::move(automations)));
        entry.set(u"subchains", Value(std::move(subchains)));
        if (builtin) {
            for (const char16_t* key : {u"tex", u"tex3d", u"geo"}) entry.set(key, orNull(own(args, key)));
        }
        out.emplace_back(std::move(entry));
    }
    return Value(std::move(out));
}

Value summarizePlans(const Value& plans, const EffectLookup& getEffect) {
    Array out;
    if (!plans.is_array()) return Value(std::move(out));
    for (const Value& plan : plans.as_array()) {
        if (!plan.is_object()) continue;
        Object entry;
        if (isType(plan, u"Branch")) {
            std::vector<std::pair<Value, Value>> arms{{own(plan, u"cond"), own(plan, u"then")}};
            const Value elif = own(plan, u"elif");
            if (elif.is_array()) {
                for (const Value& branch : elif.as_array()) {
                    if (branch.is_object()) arms.emplace_back(own(branch, u"cond"), own(branch, u"then"));
                }
            }
            arms.emplace_back(Value(true), own(plan, u"else"));
            Array reachable;
            for (const auto& [cond, body] : arms) {
                if (jsv::strict_equals(cond, Value(false))) continue;
                reachable.push_back(summarizePlans(body, getEffect));
                if (jsv::strict_equals(cond, Value(true))) break;
            }
            entry.set(u"type", Value(u"Branch"));
            entry.set(u"active", Value(std::move(reachable)));
        } else if (own(plan, u"chain").is_array()) {
            entry.set(u"write", orNull(own(plan, u"write")));
            entry.set(u"write3d", orNull(own(plan, u"write3d")));
            entry.set(u"chain", summarizeSteps(own(plan, u"chain"), getEffect));
        } else {
            continue;
        }
        out.emplace_back(std::move(entry));
    }
    return Value(std::move(out));
}

} // namespace

void setProgramSeed(Value& compiled, const Value& seed) {
    const bool clear = seed.is_null() || seed.is_undefined();
    if (!clear) {
        const double number = seed.is_number() ? seed.as_number() : -1;
        if (std::trunc(number) != number || number < 0 || number > 4294967295.0) {
            throw JsError(u"RangeError", u"A seed is a whole number from 0 to 4294967295, got " + jsv::to_string(seed));
        }
    }
    if (!compiled.is_object()) return;
    if (clear) compiled.as_object().erase(u"seed");
    else compiled.as_object().set(u"seed", seed);
}

std::optional<Binding> bindingOf(const Value& compiled, double stepIndex, const JsString& param) {
    const auto place = placeOf(compiled, stepIndex);
    if (!place) return std::nullopt;
    const Value& step = stepOf(compiled, *place);
    const auto letNamed = [&](const Value& name) {
        return name.is_string() && bindingFor(step, name.as_string(), nullptr) ? std::optional(name.as_string()) : std::nullopt;
    };
    const Value source = own(own(step, u"randomSources"), param);
    if (jsv::truthy(source)) {
        return Binding{u"random", isType(source, u"Ident") ? letNamed(own(source, u"name")) : std::nullopt};
    }
    if (const auto let = letNamed(own(own(own(step, u"args"), param), u"_varRef"))) return Binding{u"random", let};
    if (jsv::truthy(own(own(step, u"inheritedSeeds"), param))) return Binding{u"inherited-seed", std::nullopt};
    return std::nullopt;
}

bool pinParameter(Value& compiled, double stepIndex, const JsString& param) {
    const StepPlace place = requireStep(compiled, stepIndex);
    const Value step = stepOf(compiled, place);
    const std::vector<RandomCall> calls = callsOf(compiled, step, param);
    if (calls.empty()) {
        if (!jsv::truthy(own(own(step, u"inheritedSeeds"), param))) return false;
        const auto sourceCall = nodeIdentity(own(step, u"sourceCall"));
        if (sourceCall && sharedByUses(compiled, *sourceCall)) throw sharedDraw(param);
        Object& target = compiled.as_object()[u"plans"].as_array()[place.plan].as_object()[u"chain"]
                             .as_array()[place.step].as_object();
        target[u"inheritedSeeds"].as_object().erase(param);
        appendTo(target, u"authoredSeeds", param);
        // Pinned here, on this element: a save writes it where a let is called.
        appendTo(target, u"pinnedSeeds", param);
        if (sourceCall) {
            const Value value = own(own(step, u"args"), param);
            editNodes(compiled, [&](std::size_t node, Object& call) {
                if (node != *sourceCall) return false;
                setKwarg(call, param, numberNode(value.as_number()));
                return true;
            });
        }
        return true;
    }
    for (const RandomCall& call : calls) {
        if (call.node && sharedByUses(compiled, *call.node)) throw sharedDraw(param);
    }
    std::map<std::size_t, std::uint32_t> seeds;
    for (const RandomCall& call : calls) {
        if (call.seeded || !call.node) continue;
        if (!call.draw) throw JsError(u"Error", u"'" + param + u"' has a random call that has not drawn");
        seeds.emplace(*call.node, draws::pinSeed(*call.draw));
    }
    // Written both where the compiled step keeps the call and in the source
    // statement, which the unparser writes for parts and maybes.
    editNodes(compiled, [&](std::size_t node, Object& call) {
        const auto seed = seeds.find(node);
        if (seed == seeds.end()) return false;
        setKwarg(call, u"seed", numberNode(seed->second));
        return true;
    });
    return true;
}

bool unpinParameter(Value& compiled, double stepIndex, const JsString& param,
                    const std::vector<std::pair<double, JsString>>& keep) {
    const auto nodes = [&](double index, const JsString& name) {
        std::set<std::size_t> out;
        for (const RandomCall& call : callsOf(compiled, stepOf(compiled, requireStep(compiled, index)), name)) {
            if (call.node) out.insert(*call.node);
        }
        return out;
    };
    std::set<std::size_t> unpinned = nodes(stepIndex, param);
    for (const auto& [index, name] : keep) {
        for (const std::size_t node : nodes(index, name)) unpinned.erase(node);
    }
    return editNodes(compiled, [&](std::size_t node, Object& call) {
        if (!unpinned.count(node) || !call.has(u"kwargs")) return false;
        Value& kwargs = call[u"kwargs"];
        if (!kwargs.is_object() || !kwargs.as_object().erase(u"seed")) return false;
        if (kwargs.as_object().keys().empty()) call.erase(u"kwargs");
        return true;
    });
}

std::optional<std::string> compiledRecompileKey(const Value& compiled, const EffectLookup& getEffect) {
    if (!compiled.is_object()) return std::nullopt;
    Object key;
    const Value decisions = own(compiled, u"compileDecisions");
    key.set(u"decisions", decisions.is_array() ? decisions : Value(Array{}));
    for (const char16_t* member : {u"render", u"gamut", u"shaders"}) key.set(member, orNull(own(compiled, member)));
    key.set(u"plans", summarizePlans(own(compiled, u"plans"), getEffect));
    return json::stringify(Value(std::move(key)));
}

} // namespace libnoisemaker::seeding
