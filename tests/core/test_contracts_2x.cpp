// Contract tests for 2.x shaders pragma, discrete integer bounds and rounding,
// inline starters, element-id state scoping, cooperating groups, and Portable v2
// definition admission.

#include "core/edit/unparser.h"
#include "core/graph/expander.h"
#include "core/lang/ast.h"
#include "core/lang/diagnostics.h"
#include "core/lang/effect_registry.h"
#include "core/lang/effect_validator.h"
#include "core/lang/lexer.h"
#include "core/lang/parser.h"
#include "core/lang/validator.h"
#include "core/value/json.h"

#include <cmath>
#include <cstdio>
#include <stdexcept>
#include <string>

namespace {

using libnoisemaker::EffectRegistry;
using libnoisemaker::JsArray;
using libnoisemaker::JsObject;
using libnoisemaker::JsText;
using libnoisemaker::JsValue;

int g_failures = 0;

void check(bool condition, const char* description) {
    if (condition) {
        std::printf("PASS: %s\n", description);
    } else {
        std::printf("FAIL: %s\n", description);
        ++g_failures;
    }
}

EffectRegistry makeTestRegistry() {
    EffectRegistry reg;
    JsObject defs;
    auto regJson = [&](const char16_t* key, const char* jsonText) {
        defs.insert(JsText(key), JsValue(libnoisemaker::json::parse(jsonText)));
    };

    regJson(u"synth/noise", R"({
      "name": "Noise", "namespace": "synth", "func": "noise", "starter": true,
      "globals": {
        "seed": { "type": "int", "default": 1, "min": 0, "max": 1000, "uniform": "seed" },
        "speed": { "type": "int", "default": 0, "min": -10, "max": 10, "uniform": "speed" },
        "unbounded": { "type": "int", "default": 0, "uniform": "unbounded" }
      },
      "passes": [
        { "name": "main", "program": "noise", "inputs": {}, "outputs": { "fragColor": "outputTex" } }
      ]
    })");

    regJson(u"synth/solid", R"({
      "name": "Solid", "namespace": "synth", "func": "solid", "starter": true,
      "globals": {
        "color": { "type": "color", "default": [1, 0, 0], "uniform": "color" }
      },
      "passes": [
        { "name": "main", "program": "solid", "inputs": {}, "outputs": { "fragColor": "outputTex" } }
      ]
    })");

    regJson(u"synth/subdivide", R"({
      "name": "Subdivide", "namespace": "synth", "func": "subdivide", "starter": true,
      "globals": {
        "tex": { "type": "surface", "default": "none", "unset": "black" },
        "mask": { "type": "surface", "default": "none", "unset": "black" },
        "seed": { "type": "int", "default": 1, "min": 0, "max": 100, "uniform": "seed" }
      },
      "passes": [
        { "name": "main", "program": "subdivide", "inputs": { "tex": "tex", "mask": "mask" }, "outputs": { "fragColor": "outputTex" } }
      ]
    })");

    regJson(u"synth/ca2d", R"({
      "name": "CA2D", "namespace": "synth", "func": "ca2d", "starter": true,
      "textures": { "global_state": { "width": 64, "height": 64, "persistent": true } },
      "globals": {
        "stateSize": { "type": "int", "default": 64, "min": 16, "max": 2048, "uniform": "stateSize" }
      },
      "passes": [
        { "name": "step", "program": "ca2d", "inputs": { "stateTex": "global_state" }, "outputs": { "fragColor": "global_state" } },
        { "name": "render", "program": "ca2dRender", "inputs": { "stateTex": "global_state" }, "outputs": { "fragColor": "outputTex" } }
      ]
    })");

    regJson(u"synth3d/ca3d", R"({
      "name": "CA3D", "namespace": "synth3d", "func": "ca3d", "starter": true,
      "textures": { "global_state": { "width": { "param": "volumeSize" }, "height": { "param": "volumeSize", "power": 2 }, "persistent": true } },
      "outputTex3d": "global_state",
      "globals": {
        "volumeSize": { "type": "int", "default": 16, "min": 8, "max": 64, "uniform": "volumeSize" }
      },
      "passes": [
        { "name": "step", "program": "ca3d", "inputs": { "stateTex": "global_state" }, "outputs": { "fragColor": "global_state" } }
      ]
    })");

    regJson(u"filter/coopWriter", R"({
      "name": "CoopWriter", "namespace": "filter", "func": "coopWriter",
      "cooperatingGroups": [
        { "group": "sharedLoop", "role": "writer", "resources": { "global_shared": "read-write" } }
      ],
      "textures": { "global_shared": { "width": "screen", "height": "screen", "persistent": true } },
      "globals": {},
      "passes": [
        { "name": "main", "program": "coopWriter", "inputs": { "inputTex": "inputTex" }, "outputs": { "fragColor": "global_shared" } }
      ]
    })");

    regJson(u"filter/coopReader", R"({
      "name": "CoopReader", "namespace": "filter", "func": "coopReader",
      "cooperatingGroups": [
        { "group": "sharedLoop", "role": "reader", "resources": { "global_shared": "read" } }
      ],
      "globals": {},
      "passes": [
        { "name": "main", "program": "coopReader", "inputs": { "sharedTex": "global_shared" }, "outputs": { "fragColor": "outputTex" } }
      ]
    })");

    reg.loadDefinitions(defs.raw());
    return reg;
}

JsObject parseSrc(const JsText& src) {
    return JsObject(libnoisemaker::parse(libnoisemaker::lexTokens(src)));
}

libnoisemaker::JsText findPassInput(const libnoisemaker::ExpandResult& expanded,
                                    const char16_t* effectKey, const char16_t* inputName) {
    for (const auto& p : expanded.passes) {
        if (p.effectKey == JsText(effectKey)) {
            for (const auto& [k, v] : p.inputs) {
                if (k == JsText(inputName)) return v;
            }
        }
    }
    return JsText();
}

libnoisemaker::JsText findPassOutput(const libnoisemaker::ExpandResult& expanded,
                                     const char16_t* effectKey, const char16_t* passName,
                                     const char16_t* outputName) {
    for (const auto& p : expanded.passes) {
        if (p.effectKey == JsText(effectKey) && p.passName.toString() == JsText(passName)) {
            for (const auto& [k, v] : p.outputs) {
                if (k == JsText(outputName)) return v;
            }
        }
    }
    return JsText();
}

bool hasDiagCode(const JsObject& validated, const char16_t* code) {
    for (const JsValue& d : validated.value(JsText(u"diagnostics")).toArray()) {
        if (d.toObject().value(JsText(u"code")).toString() == JsText(code)) return true;
    }
    return false;
}

}  // namespace

int main() {
    const EffectRegistry reg = makeTestRegistry();

    // 1. shaders pragma at all three 1.x precisions + rejection of invalid forms.
    for (const char16_t* version : {u"1", u"1.0", u"1.0.353"}) {
        const JsText src = JsText(u"search synth\nshaders ") + version + u"\nnoise().write(o0)\nrender(o0)\n";
        const JsObject ast = parseSrc(src);
        check(ast.value(JsText(u"shaders")).isObject()
                  && ast.value(JsText(u"shaders")).toObject().value(JsText(u"value")).toString() == JsText(version),
              "parser records shaders pragma precision");
        const JsObject validated = libnoisemaker::validate(ast, reg);
        check(validated.value(JsText(u"shaders")).toString() == JsText(version),
              "validator carries shaders pragma version");
        const libnoisemaker::JsString unparsed =
            libnoisemaker::unparse(validated.raw(), libnoisemaker::Value(), libnoisemaker::UnparseOptions{}, reg);
        check(unparsed.find(libnoisemaker::JsString(u"shaders ") + version) != libnoisemaker::JsString::npos,
              "unparser preserves shaders pragma");
    }
    {
        bool threwBeforeSearch = false;
        try {
            parseSrc(JsText(u"shaders 1\nsearch synth\nnoise().write(o0)\n"));
        } catch (const libnoisemaker::DslSyntaxError&) {
            threwBeforeSearch = true;
        }
        check(threwBeforeSearch, "shaders pragma before search is rejected with syntax error");

        bool threwVersion2 = false;
        try {
            parseSrc(JsText(u"search synth\nshaders 2\nnoise().write(o0)\n"));
        } catch (const libnoisemaker::DslSyntaxError&) {
            threwVersion2 = true;
        }
        check(threwVersion2, "shaders 2 pragma is rejected as non-1.x");
    }

    // 2. discrete int JS Math.round before clamp + |x| >= 2^24 refusal (S016).
    {
        const JsText src = JsText(
            u"search synth\n"
            u"noise(speed: -2.5).write(o0)\n"
            u"noise(speed: 2.5).write(o1)\n"
            u"noise(speed: 0.49999999999999994).write(o2)\n"
            u"noise(speed: -0.0).write(o3)\n"
            u"noise(speed: 25.4).write(o4)\n"
            u"noise(unbounded: 16777216).write(o5)\n"
            u"noise(unbounded: -16777216).write(o6)\n"
            u"noise(unbounded: 16777215.5).write(o7)\n"
            u"render(o0)\n");
        const JsObject validated = libnoisemaker::validate(parseSrc(src), reg);
        const JsArray plans = validated.value(JsText(u"plans")).toArray();
        auto argVal = [&](int planIdx, const char16_t* key) -> double {
            return plans.at(planIdx).toObject().value(JsText(u"chain")).toArray()
                .at(0).toObject().value(JsText(u"args")).toObject().value(JsText(key)).toDouble();
        };
        check(argVal(0, u"speed") == -2.0, "discrete int rounds -2.5 toward +Infinity to -2");
        check(argVal(1, u"speed") == 3.0, "discrete int rounds 2.5 toward +Infinity to 3");
        check(argVal(2, u"speed") == 0.0, "discrete int rounds 0.49999999999999994 to 0");
        const double negZeroResult = argVal(3, u"speed");
        check(negZeroResult == 0.0 && !std::signbit(negZeroResult), "discrete int canonicalizes -0.0 to +0");
        check(argVal(4, u"speed") == 10.0, "discrete int rounds then clamps out-of-range value");
        check(hasDiagCode(validated, u"S002"), "out-of-range discrete int emits S002");
        int s016Count = 0;
        for (const JsValue& d : validated.value(JsText(u"diagnostics")).toArray()) {
            if (d.toObject().value(JsText(u"code")).toString() == JsText(u"S016")) ++s016Count;
        }
        check(s016Count == 3, "values at or rounding to |x| >= 2^24 emit S016 (got 3)");
        check(argVal(5, u"unbounded") == 0.0 && argVal(6, u"unbounded") == 0.0 && argVal(7, u"unbounded") == 0.0,
              "rejected >= 2^24 integer arguments fall back to default");
    }

    // 3. inline starters compile on 2.x, bind first unset surface input without overwriting authored inputs,
    //    and are rejected under shaders 1 / 1.0 / 1.0.353.
    {
        const JsText src = JsText(
            u"search synth\n"
            u"noise().subdivide().write(o0)\n"
            u"render(o0)\n");
        const JsObject validated = libnoisemaker::validate(parseSrc(src), reg);
        check(!hasDiagCode(validated, u"S005"), "inline starter compiles on 2.x with no S005");
        const JsObject step1 = validated.value(JsText(u"plans")).toArray().at(0).toObject()
            .value(JsText(u"chain")).toArray().at(1).toObject();
        check(step1.value(JsText(u"inlineStarter")).toBool(false), "validator marks inlineStarter on 2.x");
        const auto expanded = libnoisemaker::expand(validated, reg);
        check(findPassInput(expanded, u"synth.subdivide", u"tex") == JsText(u"node_0_out"),
              "inline starter binds chained image to first unset surface input");
        check(findPassInput(expanded, u"synth.subdivide", u"mask") == JsText(u"none"),
              "inline starter leaves second surface input untouched");
    }
    {
        // Authored first surface input is preserved; chained image binds to next unset surface input.
        const JsText src = JsText(
            u"search synth\n"
            u"solid(color: #00ff00).write(o1)\n"
            u"noise().subdivide(tex: read(o1)).write(o0)\n"
            u"render(o0)\n");
        const JsObject validated = libnoisemaker::validate(parseSrc(src), reg);
        check(!hasDiagCode(validated, u"S005"), "inline starter with explicit first surface compiles on 2.x");
        const auto expanded = libnoisemaker::expand(validated, reg);
        check(findPassInput(expanded, u"synth.subdivide", u"tex") == JsText(u"global_o1"),
              "explicitly authored surface input on inline starter is never replaced");
        check(findPassInput(expanded, u"synth.subdivide", u"mask") == JsText(u"node_2_out"),
              "chained image fills next unset surface input when first is authored");
    }
    for (const char16_t* version : {u"1", u"1.0", u"1.0.353"}) {
        const JsText src = JsText(u"search synth\nshaders ") + version + u"\nnoise().subdivide().write(o0)\nrender(o0)\n";
        const JsObject validated = libnoisemaker::validate(parseSrc(src), reg);
        check(hasDiagCode(validated, u"S005"), "inline starter emits S005 under shaders 1.x pragma");
    }

    // 4. _id: state keying + private-state isolation between 2D and 3D CA + cooperatingGroups sharing.
    {
        const JsText src = JsText(
            u"search synth, synth3d\n"
            u"ca2d(_id: \"hero2d\").ca3d(_id: \"hero3d\").write(o0)\n"
            u"render(o0)\n");
        const JsObject validated = libnoisemaker::validate(parseSrc(src), reg);
        check(validated.value(JsText(u"diagnostics")).toArray().isEmpty(), "_id: compiles without diagnostics");
        const auto expanded = libnoisemaker::expand(validated, reg);
        check(expanded.textureSpecs.contains(JsText(u"global_state_id_hero2d@synth.ca2d")),
              "2D CA with _id keys global_state by id_hero2d@synth.ca2d");
        check(expanded.textureSpecs.contains(JsText(u"global_state_id_hero3d@synth3d.ca3d")),
              "3D CA with _id keys global_state by id_hero3d@synth3d.ca3d");
    }
    {
        // Without _id:, 2D CA and 3D CA in one chain still isolate their private global_state on 2.x!
        const JsText src = JsText(
            u"search synth, synth3d\n"
            u"ca2d().ca3d().write(o0)\n"
            u"render(o0)\n");
        const JsObject validated = libnoisemaker::validate(parseSrc(src), reg);
        const auto expanded = libnoisemaker::expand(validated, reg);
        const JsText ca2dState = findPassOutput(expanded, u"synth.ca2d", u"step", u"fragColor");
        const JsText ca3dState = findPassOutput(expanded, u"synth3d.ca3d", u"step", u"fragColor");
        check(!ca2dState.isEmpty() && !ca3dState.isEmpty() && ca2dState != ca3dState,
              "2D CA and 3D CA in one chain never share private state by name match alone");
    }
    {
        // Cooperating group members DO share their declared resource.
        const JsText src = JsText(
            u"search synth, filter\n"
            u"noise().coopWriter().coopReader().write(o0)\n"
            u"render(o0)\n");
        const JsObject validated = libnoisemaker::validate(parseSrc(src), reg);
        const auto expanded = libnoisemaker::expand(validated, reg);
        const JsText written = findPassOutput(expanded, u"filter.coopWriter", u"main", u"fragColor");
        const JsText read = findPassInput(expanded, u"filter.coopReader", u"sharedTex");
        check(!written.isEmpty() && written == read, "declared cooperatingGroups share their declared global resource");
    }

    // 5. Portable v2 format admission + new 2.x definition fields + object-keyed passes.
    {
        const JsObject validV2(libnoisemaker::json::parse(R"({
          "format": "noisemaker-portable-effect",
          "version": 2,
          "name": "Demo",
          "namespace": "synth",
          "func": "demo",
          "starter": true,
          "tiling": "exact",
          "samplingRadius": 0,
          "loopLevel": "exact",
          "cooperatingGroups": [],
          "globals": {
            "mode": {
              "type": "int",
              "default": 0,
              "choices": { "a": 0, "b": 1 },
              "displayOrder": ["b", "a"],
              "ui": { "control": "dropdown" }
            },
            "tex": {
              "type": "surface",
              "default": "none",
              "unset": "black",
              "ui": { "category": "input" }
            }
          },
          "passes": [
            { "name": "main", "program": "demo", "inputs": {}, "outputs": { "fragColor": "outputTex" } }
          ]
        })"));
        const auto errs = libnoisemaker::validateEffectDefinition(validV2);
        check(errs.empty(), "Portable v2 definition with 2.x metadata fields validates cleanly");

        const JsObject badVersion(libnoisemaker::json::parse(R"({
          "format": "noisemaker-portable-effect",
          "version": 3,
          "name": "Future",
          "namespace": "synth",
          "func": "future",
          "globals": {},
          "passes": [{ "name": "main", "program": "future", "inputs": {}, "outputs": { "fragColor": "outputTex" } }]
        })"));
        check(!libnoisemaker::validateEffectDefinition(badVersion).empty(),
              "Portable definition with unsupported version 3 is refused");

        const JsObject badFormat(libnoisemaker::json::parse(R"({
          "format": "unknown-format",
          "version": 2,
          "name": "BadFmt",
          "namespace": "synth",
          "func": "badFmt",
          "globals": {},
          "passes": [{ "name": "main", "program": "badFmt", "inputs": {}, "outputs": { "fragColor": "outputTex" } }]
        })"));
        check(!libnoisemaker::validateEffectDefinition(badFormat).empty(),
              "Portable definition with unknown format is refused");
    }

    if (g_failures > 0) {
        std::printf("TOTAL FAILURES: %d\n", g_failures);
        return 1;
    }
    std::printf("ALL 2.x CONTRACT CHECKS PASSED\n");
    return 0;
}
