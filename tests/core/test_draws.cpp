// The seeded-draw functions against the reference's vectors
// (parity/seeded-draws.json is its shaders/tests/fixtures/seeded-draws.json),
// and the draw-key names through the migration entries.

#include "check.h"
#include "core/edit/jsv.h"
#include "core/lang/arg_values.h"
#include "core/lang/draws.h"
#include "core/lang/migration_entries.h"
#include "core/lang/randomize.h"
#include "core/value/json.h"

#include <cstdio>
#include <fstream>
#include <limits>
#include <optional>
#include <sstream>

namespace {

using namespace libnoisemaker;

double number(const JsObject& row, const char16_t* key) {
    const JsValue value = row.value(JsText(key));
    if (value.isDouble()) return value.toDouble();
    const JsText text = value.toString();
    if (text == JsText(u"NaN")) return std::numeric_limits<double>::quiet_NaN();
    NM_CHECK(text == JsText(u"Infinity"));
    return std::numeric_limits<double>::infinity();
}

std::uint32_t u32(const JsObject& row, const char16_t* key) { return static_cast<std::uint32_t>(number(row, key)); }

std::optional<double> given(const JsObject& options, const char16_t* key) {
    if (options.value(JsText(key)).isUndefined()) return std::nullopt;
    return number(options, key);
}

template <class Call>
JsString raised(Call call) {
    try {
        call();
    } catch (const JsError& error) {
        return error.name();
    }
    return {};
}

void vectors() {
    std::ifstream file("parity/seeded-draws.json", std::ios::binary);
    NM_CHECK(file.good());
    std::stringstream text;
    text << file.rdbuf();
    const JsObject all = JsValue(json::parse(text.str())).toObject();
    const auto rows = [&](const char16_t* name) {
        const JsArray out = all.value(JsText(name)).toArray();
        NM_CHECK(!out.isEmpty());
        return out;
    };
    for (const JsValue& value : rows(u"mix32")) {
        const JsObject row = value.toObject();
        const std::uint32_t x = u32(row, u"x");
        NM_CHECK(draws::mix32(x) == u32(row, u"mix32"));
        NM_CHECK(draws::unmix32(x) == u32(row, u"unmix32"));
        NM_CHECK(draws::unmix32(draws::mix32(x)) == x);
    }
    for (const JsValue& value : rows(u"fnv1a32")) {
        const JsObject row = value.toObject();
        NM_CHECK(draws::fnv1a32(row.value(u"text").toString()) == u32(row, u"fnv1a32"));
    }
    for (const JsValue& value : rows(u"draws")) {
        const JsObject row = value.toObject();
        NM_CHECK(draws::drawU32(number(row, u"seed"), row.value(u"key").toString()) == u32(row, u"u"));
    }
    for (const JsValue& value : rows(u"randInt")) {
        const JsObject row = value.toObject();
        NM_CHECK(draws::randIntFrom(u32(row, u"u"), number(row, u"min"), number(row, u"max")) == number(row, u"value"));
    }
    for (const JsValue& value : rows(u"rand")) {
        const JsObject row = value.toObject();
        NM_CHECK(draws::randFrom(u32(row, u"u"), number(row, u"min"), number(row, u"max")) == number(row, u"value"));
    }
    for (const JsValue& value : rows(u"pick")) {
        const JsObject row = value.toObject();
        NM_CHECK(draws::pickIndex(u32(row, u"u"), u32(row, u"length")) == u32(row, u"index"));
    }
    for (const JsValue& value : rows(u"chance")) {
        const JsObject row = value.toObject();
        NM_CHECK(draws::chanceFrom(u32(row, u"u"), number(row, u"p")) == row.value(u"value").toBool());
    }
    for (const JsValue& value : rows(u"randColor")) {
        const JsObject row = value.toObject();
        const JsObject options = row.value(u"given").toObject();
        const JsObject components = row.value(u"components").toObject();
        const std::uint32_t u = u32(row, u"u");
        for (const JsText& name : components.keys()) {
            NM_CHECK(draws::colorComponentDraw(u, name) == components.value(name).toDouble());
        }
        NM_CHECK(draws::randColorFrom(u, given(options, u"h"), given(options, u"s"), given(options, u"v"))
                 == row.value(u"value").toString());
    }
    for (const JsValue& value : rows(u"pin")) {
        const JsObject row = value.toObject();
        NM_CHECK(draws::pinSeed(u32(row, u"u")) == u32(row, u"seed"));
        NM_CHECK(draws::drawU32(number(row, u"seed"), draws::kPinKey) == u32(row, u"u"));
    }
    for (const JsValue& value : rows(u"keys")) {
        const JsObject row = value.toObject();
        std::vector<JsString> segments;
        for (const JsValue& segment : row.value(u"segments").toArray()) segments.push_back(segment.toString());
        NM_CHECK(draws::joinKey(segments) == row.value(u"key").toString());
    }
    for (const JsValue& value : rows(u"errors")) {
        const JsObject row = value.toObject();
        const JsText call = row.value(u"call").toString();
        const JsArray args = row.value(u"args").toArray();
        // A key that is not a string does not compile here.
        if (call == JsText(u"drawU32") && !args[1].isString()) continue;
        const JsObject numbers{{u"a", args[0]}, {u"b", args[1]}, {u"c", args.size() > 2 ? args[2] : JsValue(0.0)}};
        const std::uint32_t u = call == JsText(u"drawU32") ? 0 : u32(numbers, u"a");
        const JsString error = raised([&] {
            if (call == JsText(u"drawU32")) draws::drawU32(number(numbers, u"a"), args[1].toString());
            else if (call == JsText(u"randInt")) draws::randIntFrom(u, number(numbers, u"b"), number(numbers, u"c"));
            else if (call == JsText(u"rand")) draws::randFrom(u, number(numbers, u"b"), number(numbers, u"c"));
            else if (call == JsText(u"pick")) draws::pickIndex(u, u32(numbers, u"b"));
            else if (call == JsText(u"chance")) draws::chanceFrom(u, number(numbers, u"b"));
            else {
                NM_CHECK(call == JsText(u"randColor"));
                const JsObject options = args[1].toObject();
                draws::randColorFrom(u, given(options, u"h"), given(options, u"s"), given(options, u"v"));
            }
        });
        NM_CHECK(error == row.value(u"error").toString());
    }
    // A span wider than a double holds stays finite and inside its bounds.
    const double wide = std::numeric_limits<double>::max();
    for (const std::uint32_t u : {0u, 1000u, 0x80000000u, 0xffffffffu}) {
        for (const double sign : {1.0, -1.0}) {
            const double value = draws::randFrom(u, -wide * sign, wide * sign);
            NM_CHECK(value >= -wide && value <= wide);
        }
    }
}

void migrationNames() {
    const auto param = [](const char16_t* op, const char16_t* name) { return drawKeyParamName(JsText(op), JsText(name)); };
    NM_CHECK(param(u"mixer.blendMode", u"blendTex") == JsText(u"tex"));
    // Through the effect's old name, whose input was renamed.
    NM_CHECK(param(u"mixer.coalesce", u"blendTex") == JsText(u"tex"));
    NM_CHECK(param(u"classicNoisedeck.noise", u"scaleX") == JsText(u"xScale"));
    // Two effects merged into synth.noise, so its inputs keep their own names.
    NM_CHECK(param(u"synth.noise", u"scaleX") == JsText(u"scaleX"));
    NM_CHECK(param(u"synth.noise", u"unknown") == JsText(u"unknown"));
    const auto split = [](const char16_t* origin, const char16_t* op, const char16_t* name) {
        return drawKeySplitParamName(JsText(origin), JsText(op), JsText(name));
    };
    NM_CHECK(split(u"classicNoisedeck.noise", u"filter.kaleido", u"sides") == JsText(u"kaleido"));
    NM_CHECK(split(u"classicNoisedeck.cellNoise", u"filter.palette", u"index") == JsText(u"palette"));
    NM_CHECK(split(u"classicNoisedeck.cellNoise", u"filter.invert", u"amount") == JsText(u"amount"));
}

JsObject numberNode(double value) { return {{u"type", u"Number"}, {u"value", value}}; }

JsObject call(const char16_t* fn, JsArray args) { return {{u"type", u"Random"}, {u"fn", fn}, {u"args", args}}; }

void resolver() {
    RandomContext ctx;
    ctx.seed = 7;
    ctx.key = u"synth.cell@cell_1/scale";
    // The draw is keyed by the place, then by the call's path in the value.
    JsValue plain = call(u"rand", {});
    const JsValue resolved = resolveRandom(plain, ctx);
    const std::uint32_t u = draws::drawU32(7, ctx.key);
    NM_CHECK(resolved.toObject().value(u"value").toDouble() == draws::randFrom(u));
    NM_CHECK(plain.toObject().value(kDraw).toDouble() == u);
    NM_CHECK(plain.toObject().value(u"type") == JsText(u"Random"));
    JsValue sum = JsObject{{u"type", u"Binary"}, {u"op", u"+"}, {u"left", numberNode(2)}, {u"right", call(u"rand", {})}};
    NM_CHECK(containsRandom(sum) && !containsRandom(numberNode(1)));
    const std::uint32_t nested = draws::drawU32(7, ctx.key + u"/o1");
    NM_CHECK(resolveRandom(sum, ctx).toObject().value(u"value").toDouble() == 2 + draws::randFrom(nested));
    NM_CHECK(sum.toObject().value(u"right").toObject().value(kDraw).toDouble() == nested);

    const auto message = [&](JsValue node) -> JsString {
        try {
            resolveRandom(node, ctx);
        } catch (const RandomCallError& error) {
            return error.message;
        }
        return {};
    };
    NM_CHECK(message(call(u"rand", {numberNode(1)})) == u"rand(min, max) requires both bounds or neither");
    NM_CHECK(message(call(u"pick", {})) == u"pick() needs at least one value");
    NM_CHECK(message(call(u"chance", {numberNode(2)})) == u"chance(p): the probability must be between 0 and 1");
    NM_CHECK(message(call(u"randInt", {numberNode(1.5), numberNode(2)}))
             == u"randInt(min, max) requires whole-number bounds, got min 1.5");
    ctx.isShadowed = [](const JsText& name) { return name == JsText(u"rand"); };
    NM_CHECK(message(call(u"rand", {})) == u"'rand' is a variable here and cannot be called");

    NM_CHECK(sourceCallsRandom(u"x + rand ()") && sourceCallsRandom(u"pick(1)"));
    NM_CHECK(!sourceCallsRandom(u"Math.rand()") && !sourceCallsRandom(u"brand()") && !sourceCallsRandom(u"rand + 1"));
}

void argumentKeys() {
    Object ordered;
    ordered.set(u"b", Value(1.0));
    ordered.set(u"a", Value(-0.0));
    ordered.set(u"skip", Value());
    NM_CHECK(argValueKey(Value(ordered)) == u"{\"a\":\"\\u0000-0\",\"b\":1}");
    NM_CHECK(argValueKey(Value()) == u"null");
    NM_CHECK(argValueKey(Value(std::numeric_limits<double>::quiet_NaN())) == u"\"\\u0000NaN\"");
}

} // namespace

int main() {
    vectors();
    migrationNames();
    resolver();
    argumentKeys();
    std::puts("test_draws: passed");
    return 0;
}
