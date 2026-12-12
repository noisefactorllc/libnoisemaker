#include "core/lang/randomize.h"

#include "core/edit/jsv.h"
#include "core/lang/ast.h"
#include "core/lang/draws.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <map>
#include <optional>

namespace libnoisemaker {
namespace {

using Path = std::vector<JsString>;

const JsText kType(u"type");
const JsText kArgs(u"args");
const JsText kKwargs(u"kwargs");
const JsText kLoc(u"loc");
const JsText kSeed(u"seed");
const JsText kValue(u"value");

JsText typeOf(const JsValue& node) { return node.isObject() ? node.toObject().value(kType).toString() : JsText(); }

bool truthyNode(const JsValue& node) { return !node.isUndefined() && !node.isNull(); }

// Arguments by position and name, for the calls with a fixed signature.
const JsList* signatureOf(const JsText& fn) {
    static const std::map<JsText, JsList> signatures = {
        {u"rand", {u"min", u"max"}},
        {u"randInt", {u"min", u"max"}},
        {u"chance", {u"p"}},
        {u"randColor", {u"h", u"s", u"v"}},
    };
    const auto it = signatures.find(fn);
    return it == signatures.end() ? nullptr : &it->second;
}

// The fields of an automation node that hold its arguments, with their names.
using Fields = std::vector<std::pair<JsText, JsText>>;
const Fields* automationArguments(const JsText& type) {
    static const std::map<JsText, Fields> fields = {
        {u"Oscillator",
         {{u"oscType", u"type"}, {u"min", u"min"}, {u"max", u"max"}, {u"speed", u"speed"}, {u"offset", u"offset"},
          {u"seed", u"seed"}}},
        {u"Midi",
         {{u"channel", u"channel"}, {u"mode", u"mode"}, {u"cc", u"cc"}, {u"nrpn", u"nrpn"}, {u"zone", u"zone"},
          {u"members", u"members"}, {u"min", u"min"}, {u"max", u"max"}, {u"sensitivity", u"sensitivity"}}},
        {u"Audio", {{u"band", u"band"}, {u"min", u"min"}, {u"max", u"max"}, {u"channel", u"channel"}}},
    };
    const auto it = fields.find(type);
    return it == fields.end() ? nullptr : &it->second;
}

bool anyRandom(const JsArray& nodes) {
    return std::any_of(nodes.begin(), nodes.end(), [](const JsValue& node) { return containsRandom(node); });
}

Path extend(const Path& path, JsString segment) {
    Path out = path;
    out.push_back(std::move(segment));
    return out;
}

JsValue withLoc(JsObject node, const JsObject& from) {
    const JsValue loc = from.value(kLoc);
    if (truthyNode(loc) && !truthyNode(node.value(kLoc))) node.insert(kLoc, loc);
    return node;
}

JsValue numberNode(double value, const JsObject& from) {
    return withLoc(JsObject{{kType, NodeKind::Number}, {kValue, value}}, from);
}

// A Number node's value. A number that is not finite is null once a `let`'s
// value has been copied; arithmetic then reads it as 0.
struct Operand {
    double value = 0;
    bool isNull = false;
    double orNaN() const { return isNull ? std::numeric_limits<double>::quiet_NaN() : value; }
};

Operand numberOf(const JsValue& node, const JsText& what) {
    if (typeOf(node) != NodeKind::Number) throw RandomCallError{node, what + u" requires a numeric argument"};
    const JsValue value = node.toObject().value(kValue);
    return {value.toDouble(), !value.isDouble()};
}

JsValue hexToColor(const JsString& hex, const JsObject& from) {
    JsArray value;
    for (const int at : {1, 3, 5}) value.append(js::JsText(hex.substr(at, 2)).toInt(nullptr, 16) / 255.0);
    value.append(1.0);
    return withLoc(JsObject{{kType, NodeKind::Color}, {kValue, value}}, from);
}

class Resolver {
public:
    explicit Resolver(const RandomContext& ctx) : ctx_(ctx) {}

    JsValue resolve(JsValue& nodeVal, const Path& path);

private:
    const RandomContext& ctx_;

    bool shadowed(const JsText& name) const { return ctx_.isShadowed && ctx_.isShadowed(name); }
    JsValue resolveCall(JsValue& nodeVal, const Path& path);
    JsValue resolvePick(JsValue& nodeVal, const Path& path);
    JsArray resolveChoices(const JsValue& nodeVal) const;
    std::uint32_t drawFor(const JsValue& nodeVal, const Path& path) const;
    JsArray resolveAll(JsArray& nodes, const Path& path);
};

JsArray Resolver::resolveAll(JsArray& nodes, const Path& path) {
    JsArray out;
    for (size_t i = 0; i < nodes.size(); ++i) {
        out.append(resolve(nodes[i], extend(path, draws::componentSegment(i))));
    }
    return out;
}

JsValue Resolver::resolve(JsValue& nodeVal, const Path& path) {
    if (!nodeVal.isObject()) return nodeVal;
    const JsText type = typeOf(nodeVal);
    if (type == NodeKind::Random) return resolveCall(nodeVal, path);
    JsObject node = nodeVal.toObject();
    if (type == NodeKind::Binary) {
        const JsText op = node.value(u"op").toString();
        const JsText label = u"'" + op + u"'";
        JsValue leftNode = node.value(u"left");
        JsValue rightNode = node.value(u"right");
        const Operand left = numberOf(resolve(leftNode, extend(path, draws::operandSegment(0))), label);
        const Operand right = numberOf(resolve(rightNode, extend(path, draws::operandSegment(1))), label);
        node.insert(u"left", leftNode);
        node.insert(u"right", rightNode);
        nodeVal = node;
        double value = 0;
        if (op == JsText(u"+")) value = left.value + right.value;
        else if (op == JsText(u"-")) value = left.value - right.value;
        else if (op == JsText(u"*")) value = left.value * right.value;
        else if (op == JsText(u"/")) {
            if (!right.isNull && right.value == 0) {
                throw RandomCallError{nodeVal, u"division by zero", u"S012", true};
            }
            value = left.value / right.value;
        } else {
            throw RandomCallError{nodeVal, u"unsupported operator '" + op + u"'"};
        }
        if (!std::isfinite(value)) {
            throw RandomCallError{nodeVal, label + u" produced a non-finite number", u"S012", true};
        }
        return numberNode(value, node);
    }
    if (type == NodeKind::Unary) {
        JsValue arg = node.value(u"arg");
        const Operand value = numberOf(resolve(arg, extend(path, draws::operandSegment(0))), u"'-'");
        node.insert(u"arg", arg);
        nodeVal = node;
        return numberNode(-value.value, node);
    }
    if (type == NodeKind::ArrayLiteral) {
        JsArray elements = node.value(u"elements").toArray();
        JsObject resolved = node;
        resolved.insert(u"elements", resolveAll(elements, path));
        node.insert(u"elements", elements);
        nodeVal = node;
        return resolved;
    }
    if (type == NodeKind::Call) {
        if (!isVectorName(node.value(u"name").toString())) return nodeVal;
        JsArray args = node.value(kArgs).toArray();
        JsObject resolved = node;
        resolved.insert(kArgs, resolveAll(args, path));
        node.insert(kArgs, args);
        if (node.value(kKwargs).isObject()) {
            JsObject kwargs = node.value(kKwargs).toObject();
            JsObject resolvedKwargs;
            for (const JsText& key : kwargs.keys()) {
                JsValue value = kwargs.value(key);
                resolvedKwargs.insert(key, resolve(value, extend(path, draws::namedSegment(key))));
                kwargs.insert(key, value);
            }
            resolved.insert(kKwargs, resolvedKwargs);
            node.insert(kKwargs, kwargs);
        }
        nodeVal = node;
        return resolved;
    }
    const Fields* fields = automationArguments(type);
    if (!fields) return nodeVal;
    JsObject resolved = node;
    for (const auto& [field, name] : *fields) {
        JsValue value = node.value(field);
        if (value.isUndefined()) continue;
        resolved.insert(field, resolve(value, extend(path, draws::namedSegment(name))));
        node.insert(field, value);
    }
    nodeVal = node;
    return resolved;
}

// The draw of a random call: from its call-level seed under the constant key,
// or from the scope's seed under the call's key.
std::uint32_t Resolver::drawFor(const JsValue& nodeVal, const Path& path) const {
    const JsObject node = nodeVal.toObject();
    const JsValue own = node.value(kKwargs).toObject().value(kSeed);
    if (!own.isUndefined()) {
        const JsValue value = own.toObject().value(kValue);
        const double seed = value.toDouble(-1);
        if (typeOf(own) != NodeKind::Number || std::trunc(seed) != seed || seed < 0 || seed > 4294967295.0) {
            throw RandomCallError{own, node.value(u"fn").toString() + u"(seed:) must be a whole number from 0 to 4294967295",
                                  typeOf(own) == NodeKind::Random ? u"S013" : u"S012"};
        }
        return draws::drawU32(seed, draws::kPinKey);
    }
    Path segments{ctx_.key};
    segments.insert(segments.end(), path.begin(), path.end());
    try {
        return draws::drawU32(ctx_.seed, draws::joinKey(segments));
    } catch (const JsError& error) {
        throw RandomCallError{nodeVal, error.message()};
    }
}

JsArray Resolver::resolveChoices(const JsValue& nodeVal) const {
    const JsObject node = nodeVal.toObject();
    if (!ctx_.choicesFor) throw RandomCallError{nodeVal, u"choices() is not available here"};
    const JsArray args = node.value(kArgs).toArray();
    if (args.size() != 2 || !truthyNode(args[0]) || !truthyNode(args[1]) || node.value(kKwargs).isObject()) {
        throw RandomCallError{nodeVal, u"choices(effect, parameter) requires an effect and a parameter"};
    }
    JsArray out;
    for (const JsText& name : ctx_.choicesFor(args[0], args[1])) {
        out.append(withLoc(JsObject{{kType, NodeKind::Ident}, {u"name", name}}, node));
    }
    return out;
}

JsValue Resolver::resolveCall(JsValue& nodeVal, const Path& path) {
    JsObject node = nodeVal.toObject();
    const JsText fn = node.value(u"fn").toString();
    if (shadowed(fn)) throw RandomCallError{nodeVal, u"'" + fn + u"' is a variable here and cannot be called"};
    if (fn == JsText(u"choices")) {
        resolveChoices(nodeVal);
        throw RandomCallError{nodeVal, u"choices() produced a list where a single value was expected. Wrap it in pick()"};
    }
    if (fn == JsText(u"pick")) return resolvePick(nodeVal, path);
    const JsList* names = signatureOf(fn);
    if (!names) throw RandomCallError{nodeVal, u"unknown random function '" + fn + u"'"};

    // Bind the arguments: positionals in order, then keywords. `seed` is the
    // call-level seed and is not an argument.
    JsArray args = node.value(kArgs).toArray();
    JsObject kwargs = node.value(kKwargs).toObject();
    if (args.size() > names->size()) {
        throw RandomCallError{nodeVal, fn + u"() takes at most " + js::numberToString(static_cast<double>(names->size()))
                                           + (names->size() == 1 ? u" argument" : u" arguments")};
    }
    for (const JsText& key : kwargs.keys()) {
        if (key == kSeed) continue;
        const std::ptrdiff_t index = names->indexOf(key);
        if (index < 0) throw RandomCallError{nodeVal, fn + u"() has no argument '" + key + u"'"};
        if (index < std::ssize(args)) {
            throw RandomCallError{nodeVal, u"'" + key + u"' is passed twice to " + fn + u"()"};
        }
    }
    std::map<JsText, JsValue> value;
    for (size_t i = 0; i < names->size(); ++i) {
        const JsText& name = (*names)[i];
        const Path at = extend(path, draws::namedSegment(name));
        if (i < args.size()) {
            value[name] = resolve(args[i], at);
        } else if (kwargs.contains(name)) {
            JsValue argument = kwargs.value(name);
            value[name] = resolve(argument, at);
            kwargs.insert(name, argument);
        }
    }
    const std::uint32_t u = drawFor(nodeVal, path);
    node.insert(kArgs, args);
    if (node.value(kKwargs).isObject()) node.insert(kKwargs, kwargs);
    node.define_hidden(kDraw, static_cast<double>(u));
    nodeVal = node;
    const auto given = [&](const char16_t* name) { return value.contains(JsText(name)); };
    try {
        if (fn == JsText(u"rand")) {
            if (given(u"min") != given(u"max")) {
                throw RandomCallError{nodeVal, u"rand(min, max) requires both bounds or neither"};
            }
            if (!given(u"min")) return numberNode(draws::randFrom(u), node);
            const JsText what(u"rand(min, max)");
            const Operand min = numberOf(value[u"min"], what);
            const Operand max = numberOf(value[u"max"], what);
            return numberNode(draws::randFrom(u, min.orNaN(), max.orNaN()), node);
        }
        if (fn == JsText(u"randInt")) {
            if (!given(u"min") || !given(u"max")) {
                throw RandomCallError{nodeVal, u"randInt(min, max) requires exactly 2 arguments"};
            }
            const JsText what(u"randInt(min, max)");
            const Operand min = numberOf(value[u"min"], what);
            const Operand max = numberOf(value[u"max"], what);
            const JsText noBound = what + u" requires whole-number bounds, got ";
            if (min.isNull) throw RandomCallError{nodeVal, noBound + u"min null"};
            if (max.isNull) {
                draws::randIntFrom(u, min.value, min.value); // checks min first
                throw RandomCallError{nodeVal, noBound + u"max null"};
            }
            return numberNode(draws::randIntFrom(u, min.value, max.value), node);
        }
        if (fn == JsText(u"chance")) {
            if (!given(u"p")) throw RandomCallError{nodeVal, u"chance(p) requires a probability"};
            const bool taken = draws::chanceFrom(u, numberOf(value[u"p"], u"chance(p)").orNaN());
            return withLoc(JsObject{{kType, NodeKind::Boolean}, {kValue, taken}}, node);
        }
        const auto component = [&](const char16_t* name) -> std::optional<double> {
            if (!given(name)) return std::nullopt;
            return numberOf(value[name], u"randColor()").orNaN();
        };
        const auto h = component(u"h");
        const auto s = component(u"s");
        const auto v = component(u"v");
        return hexToColor(draws::randColorFrom(u, h, s, v), node);
    } catch (const JsError& error) {
        throw RandomCallError{nodeVal, error.message()};
    }
}

JsValue Resolver::resolvePick(JsValue& nodeVal, const Path& path) {
    JsObject node = nodeVal.toObject();
    for (const JsText& key : node.value(kKwargs).toObject().keys()) {
        if (key != kSeed) throw RandomCallError{nodeVal, u"pick() has no argument '" + key + u"'"};
    }
    JsArray items;
    JsArray args = node.value(kArgs).toArray();
    for (size_t i = 0; i < args.size(); ++i) {
        if (typeOf(args[i]) == NodeKind::Random && args[i].toObject().value(u"fn") == JsText(u"choices")) {
            if (shadowed(u"choices")) {
                throw RandomCallError{args[i], u"'choices' is a variable here and cannot be called"};
            }
            for (const JsValue& choice : resolveChoices(args[i])) items.append(choice);
        } else {
            items.append(resolve(args[i], extend(path, draws::argSegment(i))));
        }
    }
    if (items.isEmpty()) throw RandomCallError{nodeVal, u"pick() needs at least one value"};
    const std::uint32_t u = drawFor(nodeVal, path);
    node.insert(kArgs, args);
    node.define_hidden(kDraw, static_cast<double>(u));
    nodeVal = node;
    return items[draws::pickIndex(u, items.size())];
}

bool isIdentifierPart(char16_t c) {
    return (c >= u'A' && c <= u'Z') || (c >= u'a' && c <= u'z') || (c >= u'0' && c <= u'9') || c == u'_';
}

} // namespace

bool isVectorName(const JsText& name) {
    return name == JsText(u"vec2") || name == JsText(u"vec3") || name == JsText(u"vec4");
}

bool containsRandom(const JsValue& nodeVal) {
    if (nodeVal.isArray()) return anyRandom(nodeVal.toArray());
    if (!nodeVal.isObject()) return false;
    const JsText type = typeOf(nodeVal);
    if (type == NodeKind::Random) return true;
    const JsObject node = nodeVal.toObject();
    if (type == NodeKind::Binary) return containsRandom(node.value(u"left")) || containsRandom(node.value(u"right"));
    if (type == NodeKind::Unary) return containsRandom(node.value(u"arg"));
    if (type == NodeKind::ArrayLiteral) return containsRandom(node.value(u"elements"));
    if (type == NodeKind::Call) {
        if (!isVectorName(node.value(u"name").toString())) return false;
        if (containsRandom(node.value(kArgs))) return true;
        const JsObject kwargs = node.value(kKwargs).toObject();
        for (const JsText& key : kwargs.keys()) {
            if (containsRandom(kwargs.value(key))) return true;
        }
        return false;
    }
    if (const Fields* fields = automationArguments(type)) {
        return std::any_of(fields->begin(), fields->end(),
                           [&](const auto& field) { return containsRandom(node.value(field.first)); });
    }
    return false;
}

bool sourceCallsRandom(const JsText& src) {
    static const JsList names = {u"rand", u"randInt", u"pick", u"chance", u"randColor", u"choices"};
    for (const JsText& name : names) {
        for (std::ptrdiff_t at = src.indexOf(name); at >= 0; at = src.indexOf(name, at + 1)) {
            if (at > 0 && (isIdentifierPart(src[at - 1]) || src[at - 1] == u'.')) continue;
            size_t next = static_cast<size_t>(at) + name.size();
            while (next < src.size() && js::isWhiteSpaceOrLineTerminator(src[next])) ++next;
            if (next < src.size() && src[next] == u'(') return true;
        }
    }
    return false;
}

JsValue resolveRandom(JsValue& node, const RandomContext& ctx, const std::vector<JsString>& path) {
    return Resolver(ctx).resolve(node, path);
}

} // namespace libnoisemaker
