// Contract tests for 2.x shaders pragma, discrete integer bounds and rounding,
// inline starters, element-id state scoping, cooperating groups, and Portable v2
// definition admission.

#include "core/catalog/legacy_1x.h"
#include "core/edit/transform.h"
#include "core/edit/unparser.h"
#include "core/graph/dsl_compiler.h"
#include "core/graph/expander.h"
#include "core/graph/graph.h"
#include "core/graph/normalize.h"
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
using libnoisemaker::JsList;
using libnoisemaker::JsObject;
using libnoisemaker::JsSet;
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

    regJson(u"synth/media", R"({
      "name": "Media", "namespace": "synth", "func": "media", "starter": true,
      "externalTexture": "imageTex",
      "globals": {},
      "passes": [
        { "name": "main", "program": "media", "inputs": { "imageTex": "imageTex" }, "outputs": { "fragColor": "outputTex" } }
      ]
    })");

    regJson(u"filter/text", R"({
      "name": "Text", "namespace": "filter", "func": "text",
      "externalTexture": "textTex",
      "globals": {},
      "passes": [
        { "name": "main", "program": "text", "inputs": { "inputTex": "inputTex", "textTex": "textTex" }, "outputs": { "fragColor": "outputTex" } }
      ]
    })");

    regJson(u"render/pointsEmit", R"({
      "name": "PointsEmit", "namespace": "render", "func": "pointsEmit",
      "globals": {
        "heightTex": { "type": "surface", "default": "none", "colorModeUniform": "fieldActive" },
        "diffuseTex": { "type": "surface", "default": "none", "colorModeUniform": "diffuseActive" }
      },
      "textures": {
        "global_xyz": { "width": 16, "height": 16, "format": "rgba32f" },
        "global_vel": { "width": 16, "height": 16, "format": "rgba32f" },
        "global_rgba": { "width": 16, "height": 16, "format": "rgba16f" }
      },
      "outputXyz": "global_xyz",
      "outputVel": "global_vel",
      "outputRgba": "global_rgba",
      "passes": [
        { "name": "emit", "program": "emit", "inputs": { "heightTex": "heightTex", "diffuseTex": "diffuseTex" }, "outputs": { "fragColor": "global_xyz" } }
      ]
    })");

    regJson(u"points/behave", R"({
      "name": "PointsBehave", "namespace": "points", "func": "behave",
      "globals": {
        "heightTex": { "type": "surface", "default": "none", "colorModeUniform": "fieldActive" },
        "diffuseTex": { "type": "surface", "default": "none", "colorModeUniform": "diffuseActive" }
      },
      "outputXyz": "global_xyz",
      "passes": [
        { "name": "step", "program": "step", "inputs": { "inputTex": "inputTex", "xyz": "inputXyz", "heightTex": "heightTex", "diffuseTex": "diffuseTex" }, "outputs": { "fragColor": "outputTex" } }
      ]
    })");

    regJson(u"synth3d/volProbe", R"({
      "name": "volProbe", "namespace": "synth3d", "func": "volProbe", "starter": true,
      "globals": {
        "volumeSize": { "type": "int", "default": 64, "min": 16, "max": 128, "uniform": "volumeSize" },
        "seed": { "type": "int", "default": 1, "min": 0, "max": 100, "uniform": "seed" }
      },
      "textures": {
        "volTex": {
          "width": { "param": "volumeSize", "default": 64 },
          "height": { "param": "volumeSize", "power": 2, "default": 64 },
          "format": "rgba16f"
        }
      },
      "outputTex3d": "volTex",
      "passes": [
        { "name": "gen", "program": "gen", "inputs": {}, "outputs": { "fragColor": "volTex" } }
      ]
    })");

    regJson(u"render/volView", R"({
      "name": "volView", "namespace": "render", "func": "volView",
      "globals": {},
      "passes": [
        { "name": "view", "program": "view", "inputs": { "vol": "inputTex3d" }, "outputs": { "fragColor": "outputTex" } }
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

    regJson(u"points/emitSt", R"({
      "name": "EmitSt", "namespace": "points", "func": "emitSt",
      "textures": {
        "global_xyz": { "width": { "param": "stateSize" }, "height": { "param": "stateSize" }, "persistent": true },
        "global_vel": { "width": { "param": "stateSize" }, "height": { "param": "stateSize" }, "persistent": true }
      },
      "outputXyz": "global_xyz",
      "outputVel": "global_vel",
      "globals": {
        "stateSize": { "type": "int", "default": 256, "min": 16, "max": 2048, "uniform": "stateSize" }
      },
      "passes": [
        { "name": "emit", "program": "emitSt", "inputs": { "inputTex": "inputTex" }, "outputs": { "fragColor": "global_xyz" } }
      ]
    })");

    regJson(u"points/behSt", R"({
      "name": "BehSt", "namespace": "points", "func": "behSt",
      "textures": {
        "global_life_data": { "width": { "param": "stateSize" }, "height": { "param": "stateSize" }, "persistent": true }
      },
      "outputXyz": "inputXyz",
      "globals": {
        "stateSize": { "type": "int", "default": 256, "min": 16, "max": 2048, "uniform": "stateSize" }
      },
      "passes": [
        { "name": "beh", "program": "behSt", "inputs": { "inputTex": "inputTex", "xyzTex": "inputXyz", "lifeTex": "global_life_data" }, "outputs": { "fragColor": "global_life_data" } }
      ]
    })");

    regJson(u"render/renSt", R"({
      "name": "RenSt", "namespace": "render", "func": "renSt",
      "textures": {
        "depthOrderA": { "width": { "param": "stateSize" }, "height": { "param": "stateSize" } }
      },
      "globals": {
        "stateSize": { "type": "int", "default": 512, "min": 16, "max": 2048, "uniform": "stateSize" }
      },
      "passes": [
        { "name": "ren", "program": "renSt", "inputs": { "xyzTex": "inputXyz", "orderTex": "depthOrderA" }, "outputs": { "fragColor": "outputTex" } }
      ]
    })");

    regJson(u"user/storeNamed", R"({
      "namespace": "user",
      "name": "storeNamed",
      "func": "storeNamed",
      "starter": true,
      "globals": {
        "direction": {
          "type": "vec3",
          "uniform": "direction",
          "default": [
            0,
            0,
            0
          ],
          "min": -5,
          "max": [
            1,
            2,
            3
          ]
        }
      },
      "textures": {
        "work": {
          "width": "100%",
          "height": "100%",
          "format": "rgba8unorm"
        }
      },
      "passes": [
        {
          "name": "fill",
          "type": "compute",
          "program": "fill",
          "workgroups": [
            8,
            8,
            1
          ],
          "storageTextures": {
            "outputBuffer": "work"
          }
        },
        {
          "name": "copy",
          "program": "copy",
          "inputs": {
            "workTex": "work"
          },
          "outputs": {
            "fragColor": "outputTex"
          },
          "uniforms": {
            "shift": "direction"
          }
        }
      ]
    })");

    regJson(u"user/storeDirect", R"({
      "namespace": "user",
      "name": "storeDirect",
      "func": "storeDirect",
      "starter": true,
      "globals": {},
      "passes": [
        {
          "name": "fill",
          "type": "compute",
          "program": "fill",
          "workgroups": [
            8,
            8,
            1
          ],
          "storageTextures": {
            "outputBuffer": "outputTex"
          }
        }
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
        // _id grammar is ^[A-Za-z][A-Za-z0-9_]*$: leading underscore or digit is rejected with S001.
        for (const char16_t* badId : {u"_leadingUnderscore", u"9digitStart", u"bad-dash"}) {
            const JsText src = JsText(u"search synth\nca2d(_id: \"") + badId + u"\").write(o0)\nrender(o0)\n";
            const JsObject validated = libnoisemaker::validate(parseSrc(src), reg);
            check(hasDiagCode(validated, u"S001"), "_id rejecting leading underscore/digit/dash emits S001");
        }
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

    // A keyed storage target must be the same texture in the writer,
    // sampler, allocation table and element state.
    {
        const JsObject graph(libnoisemaker::Value(libnoisemaker::compileGraphJson(
            u"search user\nstoreNamed(_id: \"probe\").write(o0)\nrender(o0)\n", reg)));
        const auto passes = graph.value(u"passes").toArray();
        const JsText work(u"id_probe@user.storeNamed_work");
        const auto fill = passes.at(0).toObject();
        const auto copy = passes.at(1).toObject();
        check(!fill.contains(u"outputs") && fill.value(u"storageTextures").toObject().value(u"outputBuffer") == work
                  && copy.value(u"inputs").toObject().value(u"workTex") == work,
              "storage-only writer and copy pass agree on the keyed texture");
        check(graph.value(u"elementKeys").toObject().value(u"probe") == JsValue(libnoisemaker::json::parse(R"({
          "op":"user.storeNamed","key":"id_probe@user.storeNamed","state":{"work":"id_probe@user.storeNamed_work"}
        })")), "element state records the texture under its authored identity");
        check(graph.value(u"textures").toObject().value(work).toObject().value(u"usage")
                  == JsValue(JsArray{u"render", u"sample", u"copySrc", u"copyDst", u"storage"})
                  && graph.value(u"allocations").toObject().value(work) == JsText(u"phys_0")
                  && graph.value(u"allocations").toObject().value(u"node_0_out") == JsText(u"phys_1"),
              "storage usage and distinct allocations survive through the copy");
        const auto specs = copy.value(u"uniformSpecs").toObject();
        check(specs.value(u"shift") == JsValue(libnoisemaker::json::parse(
                  R"({"type":"vec3","min":[-5,-5,-5],"max":[1,2,3]})"))
                  && specs.value(u"shift") == specs.value(u"direction"),
              "renamed vec3 uniform inherits scalar and per-component bounds");
        check(graph.value(u"camera") == JsValue(libnoisemaker::json::parse(R"({
          "source":"default","fields":{"pos":[0,0,5],"target":[0,0,0],"up":[0,1,0],
          "fov":60,"height":2,"near":0.1,"far":1000},"bound":[]
        })")), "ordinary graph carries the default view");
    }
    {
        const JsObject direct(libnoisemaker::Value(libnoisemaker::compileGraphJson(
            u"search user\nstoreDirect().write(o0)\nrender(o0)\n", reg)));
        const auto passes = direct.value(u"passes").toArray();
        check(passes.size() == 1 && !direct.contains(u"elementKeys")
                  && passes.at(0).toObject().value(u"storageTextures").toObject().value(u"outputBuffer") == JsText(u"global_o0")
                  && direct.value(u"allocations").toObject().isEmpty(),
              "a final storage write goes to the surface without a pooled copy");
        const JsObject chained(libnoisemaker::Value(libnoisemaker::compileGraphJson(
            u"search user, filter\nstoreDirect().text().write(o0)\nrender(o0)\n", reg)));
        const auto chain = chained.value(u"passes").toArray();
        check(chain.at(0).toObject().value(u"storageTextures").toObject().value(u"outputBuffer") == JsText(u"node_0_out")
                  && chain.at(1).toObject().value(u"inputs").toObject().value(u"inputTex") == JsText(u"node_0_out")
                  && chained.value(u"textures").toObject().value(u"node_0_out").toObject().value(u"usage")
                      == JsValue(JsArray{u"render", u"sample", u"storage", u"copySrc", u"copyDst"}),
              "an intermediate storage write supplies a storage-capable chain input");
    }
    {
        const JsObject graph(libnoisemaker::Value(libnoisemaker::compileGraphJson(
            u"search synth, filter\nnoise().coopWriter(_id: \"abc\").coopReader(_id: \"def\").write(o0)\nrender(o0)\n", reg)));
        const auto reader = graph.value(u"stepStateKeys").toObject().value(u"2").toObject();
        check(reader.value(u"shared").toObject().value(u"global_shared") == JsValue(libnoisemaker::json::parse(R"({
          "step":2,"op":"filter.coopReader","identity":"def","group":"sharedLoop","role":"reader",
          "resource":"global_shared","resourceRole":"read","ownerStep":1,"ownerOp":"filter.coopWriter",
          "ownerIdentity":"abc","ownerKey":"id_abc@filter.coopWriter","key":"global_shared_id_abc@filter.coopWriter"
        })")), "a reader records the cooperating writer's step, identity and scoped name");
    }

    // A starter can replace an interior effect only in the current edition.
    for (const bool legacy : {false, true}) {
        const JsText source = JsText(u"search synth, filter\n") + (legacy ? u"shaders 1\n" : u"")
                            + u"noise().text().write(o0)\nrender(o0)\n";
        const auto compiled = libnoisemaker::validate(parseSrc(source), reg).raw();
        const libnoisemaker::Value empty(libnoisemaker::Object{});
        const auto replace = [&](const char16_t* name) {
            return JsObject(libnoisemaker::replace_effect(compiled, 1, name, empty, empty, reg));
        };
        const auto changed = replace(u"synth.noise");
        check(changed.value(u"success").toBool() == !legacy, "transform enforces inline starter edition rules");
        if (!legacy && changed.value(u"success").toBool()) {
            const auto chain = changed.value(u"program").toObject().value(u"plans").toArray().at(0)
                                   .toObject().value(u"chain").toArray();
            check(chain.at(1).toObject().value(u"inlineStarter").toBool()
                      && chain.at(1).toObject().value(u"op") == JsText(u"synth.noise"),
                  "replacement preserves inline starter metadata");
        }
        check(replace(u"\u00a0").value(u"error") == JsText(u"Invalid replacement effect name: expected a non-empty string")
                  && !replace(u"toString").value(u"success").toBool(),
              "transform rejects whitespace and inherited names");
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
          "cooperatingGroups": [
            { "group": "demoGroup", "role": "owner", "resources": { "global_demo": "write" } }
          ],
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

    // 6. Dual-edition particle emitter stateSize preservation + normalization/Graph round-trip.
    {
        const JsText src2 = JsText(
            u"search synth, points, render\n"
            u"solid().emitSt(stateSize: 64).behSt().renSt().emitSt().behSt().renSt().write(o0)\n"
            u"render(o0)\n");
        const JsObject val2 = libnoisemaker::validate(parseSrc(src2), reg);
        check(val2.value(JsText(u"diagnostics")).toArray().isEmpty(), "2.x multi-emitter chain validates cleanly");
        const auto exp2 = libnoisemaker::expand(val2, reg);
        check(exp2.errors.isEmpty(), "2.x multi-emitter chain expands cleanly");
        libnoisemaker::JsVector<const libnoisemaker::ExpandedPass*> emits, behs, rens;
        for (const auto& p : exp2.passes) {
            if (p.effectFunc.toString() == JsText(u"emitSt")) emits.append(&p);
            if (p.effectFunc.toString() == JsText(u"behSt")) behs.append(&p);
            if (p.effectFunc.toString() == JsText(u"renSt")) rens.append(&p);
        }
        check(emits.size() == 2 && behs.size() == 2 && rens.size() == 2, "two emitters/behaviors/renderers expanded");
        const JsText emit0Node = emits[0]->nodeId.toString();
        const JsText emit1Node = emits[1]->nodeId.toString();
        check(!emits[0]->inheritsStateSize && !emits[1]->inheritsStateSize, "emitters do not set inheritsStateSize");
        check(behs[0]->inheritsStateSize && behs[0]->uniforms.value(JsText(u"stateSize")).toDouble() == 64.0
                  && behs[0]->uniforms.value(JsText(u"stateSize_") + emit0Node).toDouble() == 64.0
                  && !behs[0]->scopedParams.contains(JsText(u"stateSize")),
              "2.x first behavior preserves emitter stateSize 64 without clobbering scopedParams");
        check(rens[0]->inheritsStateSize && rens[0]->uniforms.value(JsText(u"stateSize")).toDouble() == 64.0
                  && rens[0]->uniforms.value(JsText(u"stateSize_") + emit0Node).toDouble() == 64.0
                  && !rens[0]->scopedParams.contains(JsText(u"stateSize")),
              "2.x first renderer preserves emitter stateSize 64");
        check(behs[1]->inheritsStateSize && behs[1]->uniforms.value(JsText(u"stateSize")).toDouble() == 256.0
                  && behs[1]->uniforms.value(JsText(u"stateSize_") + emit1Node).toDouble() == 256.0,
              "2.x second emitter resets own default stateSize 256");
        check(rens[1]->inheritsStateSize && rens[1]->uniforms.value(JsText(u"stateSize")).toDouble() == 256.0
                  && rens[1]->uniforms.value(JsText(u"stateSize_") + emit1Node).toDouble() == 256.0,
              "2.x second renderer inherits second emitter stateSize 256");

        // Verify raw -> normalizeGraphJson -> Graph::fromJson round-trips inheritsStateSize.
        libnoisemaker::Object rawGraph;
        libnoisemaker::Array rawPasses;
        rawPasses.push_back(libnoisemaker::toRawPassJson(*behs[0]));
        rawGraph.set(u"passes", libnoisemaker::Value(std::move(rawPasses)));
        rawGraph.set(u"programs", exp2.programs.raw());
        rawGraph.set(u"textures", libnoisemaker::Value(libnoisemaker::Object{}));
        const libnoisemaker::Value normGraph =
            libnoisemaker::normalizeGraphJson(libnoisemaker::Value(std::move(rawGraph)), reg.defineMap().raw());
        const auto& normPass0 = normGraph.as_object().find(u"passes")->as_array()[0].as_object();
        check(normPass0.has(u"inheritsStateSize") && normPass0.find(u"inheritsStateSize")->as_bool(),
              "normalizeGraphJson preserves inheritsStateSize");
        const libnoisemaker::Graph parsedGraph = libnoisemaker::Graph::fromJson(libnoisemaker::json::stringify(normGraph));
        check(parsedGraph.passes.size() == 1 && parsedGraph.passes[0].inheritsStateSize,
              "Graph::fromJson preserves inheritsStateSize");

        const JsText src1 = JsText(
            u"search synth, points, render\n"
            u"shaders 1\n"
            u"solid().emitSt(stateSize: 64).behSt().renSt().write(o0)\n"
            u"render(o0)\n");
        const JsObject val1 = libnoisemaker::validate(parseSrc(src1), reg);
        const auto exp1 = libnoisemaker::expand(val1, reg);
        const libnoisemaker::ExpandedPass* legBeh = nullptr;
        for (const auto& p : exp1.passes) {
            if (p.effectFunc.toString() == JsText(u"behSt")) legBeh = &p;
        }
        check(legBeh && legBeh->inheritsStateSize && legBeh->uniforms.value(JsText(u"stateSize")).toDouble() == 64.0,
              "shaders 1 keeps the emitter's stateSize downstream");
    }

    // 7. particle surface forwarding + _id: externalTexture keying.
    {
        const JsText pSrc = JsText(
            u"search synth, render, points\n"
            u"solid().pointsEmit(heightTex: o1, diffuseTex: o2)"
            u".behave()"
            u".behave(heightTex: o3)"
            u".behave()"
            u".pointsEmit(heightTex: none, diffuseTex: none)"
            u".behave()"
            u".write(o0)\nrender(o0)\n");
        const JsObject pv = libnoisemaker::validate(parseSrc(pSrc), reg);
        check(pv.value(JsText(u"diagnostics")).toArray().isEmpty(), "particle surface forwarding chain validates");
        const auto pe = libnoisemaker::expand(pv, reg);
        check(pe.errors.isEmpty(), "particle surface forwarding chain expands");
        libnoisemaker::JsVector<const libnoisemaker::ExpandedPass*> behPasses;
        for (const auto& p : pe.passes) {
            if (p.effectFunc.toString() == JsText(u"behave")) behPasses.append(&p);
        }
        auto inputOf = [](const libnoisemaker::ExpandedPass* p, const char16_t* key) -> JsText {
            for (const auto& kv : p->inputs) {
                if (kv.first == JsText(key)) return kv.second;
            }
            return JsText();
        };
        check(behPasses.size() == 4, "four behave passes expanded");
        if (behPasses.size() == 4) {
            check(inputOf(behPasses[0], u"heightTex") == JsText(u"global_o1")
                      && inputOf(behPasses[0], u"diffuseTex") == JsText(u"global_o2")
                      && behPasses[0]->uniforms.value(JsText(u"fieldActive")).toInt() == 1
                      && behPasses[0]->uniforms.value(JsText(u"diffuseActive")).toInt() == 1,
                  "behave 0 inherits emitter heightTex/diffuseTex and active flags");
            check(inputOf(behPasses[1], u"heightTex") == JsText(u"global_o3")
                      && inputOf(behPasses[1], u"diffuseTex") == JsText(u"global_o2"),
                  "behave 1 overrides heightTex while inheriting diffuseTex");
            check(inputOf(behPasses[2], u"heightTex") == JsText(u"global_o1")
                      && inputOf(behPasses[2], u"diffuseTex") == JsText(u"global_o2"),
                  "behave 2 inherits original emitter heightTex after sibling override");
            check(inputOf(behPasses[3], u"heightTex") != JsText(u"global_o1")
                      && behPasses[3]->uniforms.value(JsText(u"fieldActive")).toInt() == 0
                      && behPasses[3]->uniforms.value(JsText(u"diffuseActive")).toInt() == 0,
                  "second emitter resets forwarded surfaces and active flags");
        }

        const JsText mSrc = JsText(
            u"search synth, filter\n"
            u"media(_id: \"photo\").text(_id: \"title\").write(o0)\n"
            u"render(o0)\n");
        const JsObject mv = libnoisemaker::validate(parseSrc(mSrc), reg);
        check(mv.value(JsText(u"diagnostics")).toArray().isEmpty(), "keyed media/text validates");
        const auto me = libnoisemaker::expand(mv, reg);
        check(me.errors.isEmpty(), "keyed media/text expands");
        bool hasMediaKey = false, hasTextKey = false;
        for (const auto& entry : me.mediaSteps) {
            const JsText tid = entry.toObject().value(JsText(u"textureId")).toString();
            if (tid == JsText(u"id_photo@synth.media_imageTex")) hasMediaKey = true;
            if (tid == JsText(u"id_title@filter.text_textTex")) hasTextKey = true;
        }
        check(hasMediaKey, "keyed media() emits id_photo@synth.media_imageTex in mediaSteps");
        check(hasTextKey, "keyed text() emits id_title@filter.text_textTex in mediaSteps");

        // Keyed volume generator scopes volumeSize across write3d/read3d handoff and emits discrete-int uniformSpecs.type.
        const JsText vSrc = JsText(
            u"search synth3d, render\n"
            u"volProbe(_id: \"volA\", volumeSize: 32).write3d(vol0, geo0)\n"
            u"read3d(vol0, geo0).volView().write(o0)\n"
            u"render(o0)\n");
        const JsObject vv = libnoisemaker::validate(parseSrc(vSrc), reg);
        check(vv.value(JsText(u"diagnostics")).toArray().isEmpty(), "keyed volProbe handoff validates");
        const auto ve = libnoisemaker::expand(vv, reg);
        check(ve.errors.isEmpty(), "keyed volProbe handoff expands");
        check(ve.textureSpecs.contains(JsText(u"id_volA@synth3d.volProbe_volTex")),
              "keyed node-local texture uses _id_ stateId prefix");
        const JsText expectedVolParam = JsText(u"volumeSize_id_volA@synth3d.volProbe");
        check(ve.textureSpecs.value(JsText(u"global_vol0")).toObject().value(JsText(u"width")).toObject()
                  .value(JsText(u"param")).toString() == expectedVolParam,
              "write3d/read3d handoff preserves _id_-keyed volumeSize param");
        check(!ve.passes.isEmpty()
                  && ve.passes[0].uniformSpecs.value(JsText(u"seed")).toObject().value(JsText(u"type")).toString()
                         == JsText(u"int"),
              "2.x uniformSpecs emits type:\"int\" for int globals");
    }

    // 8. Portable v2 [2]-only admission (rejects Portable v1, and package fields with no format)
    //    plus strict tiling/loopLevel validation.
    {
        const JsObject portableV1(libnoisemaker::json::parse(R"({
          "format": "noisemaker-portable-effect",
          "version": 1,
          "name": "LegacyPortable",
          "namespace": "user",
          "func": "legacyPortable",
          "globals": {},
          "passes": [{ "name": "main", "program": "legacyPortable", "inputs": {}, "outputs": { "fragColor": "outputTex" } }]
        })"));
        check(!libnoisemaker::validateEffectDefinition(portableV1).empty(),
              "Portable definition with version 1 is rejected (only version 2 admitted)");

        const JsObject formatlessLegacy(libnoisemaker::json::parse(R"({
          "version": 1,
          "name": "FormatlessLegacy",
          "namespace": "synth",
          "func": "formatlessLegacy",
          "globals": {},
          "passes": [{ "name": "main", "program": "formatlessLegacy", "inputs": {}, "outputs": { "fragColor": "outputTex" } }]
        })"));
        const auto formatlessErrors = libnoisemaker::validateEffectDefinition(formatlessLegacy);
        check(formatlessErrors.size() == 1 && formatlessErrors[0] == "Unknown definition field 'version'",
              "version is a package field: a definition with no format marker has none");

        const JsObject validOverlapNoise(libnoisemaker::json::parse(R"({
          "format": "noisemaker-portable-effect",
          "version": 2,
          "name": "OverlapNoise",
          "namespace": "user",
          "func": "overlapNoise",
          "tiling": "overlap",
          "samplingRadius": 1,
          "loopLevel": "noise",
          "globals": {},
          "passes": [{ "name": "main", "program": "overlapNoise", "inputs": {}, "outputs": { "fragColor": "outputTex" } }]
        })"));
        check(libnoisemaker::validateEffectDefinition(validOverlapNoise).empty(),
              "Authoritative tiling 'overlap' with scalar samplingRadius and loopLevel 'noise' are admitted");

        const JsObject validOverlapExpr(libnoisemaker::json::parse(R"({
          "format": "noisemaker-portable-effect",
          "version": 2,
          "name": "OverlapExpr",
          "namespace": "user",
          "func": "overlapExpr",
          "tiling": "overlap",
          "samplingRadius": {
            "max": [
              { "px": 4, "renderScale": true },
              { "param": "radius", "scale": 1.5, "add": 1, "min": 0, "max": 16, "abs": true, "renderScale": true },
              { "sum": [{ "px": 1 }, { "prod": [{ "param": "radius" }, { "px": 2 }] }] }
            ]
          },
          "loopLevel": "noise",
          "globals": { "radius": { "type": "float", "default": 2.0 } },
          "passes": [{ "name": "main", "program": "overlapExpr", "inputs": {}, "outputs": { "fragColor": "outputTex" } }]
        })"));
        check(libnoisemaker::validateEffectDefinition(validOverlapExpr).empty(),
              "Authoritative tiling 'overlap' with expression samplingRadius (px/param/max/sum/prod) is admitted");

        const JsObject validTilingNone(libnoisemaker::json::parse(R"({
          "format": "noisemaker-portable-effect",
          "version": 2,
          "name": "TilingNone",
          "namespace": "user",
          "func": "tilingNone",
          "tiling": "none",
          "tilingReason": "reads frame history",
          "globals": {},
          "passes": [{ "name": "main", "program": "tilingNone", "inputs": {}, "outputs": { "fragColor": "outputTex" } }]
        })"));
        check(libnoisemaker::validateEffectDefinition(validTilingNone).empty(),
              "Authoritative tiling 'none' with tilingReason is admitted");

        for (const char* badJson : {
            R"({"format":"noisemaker-portable-effect","version":2,"name":"Bad","namespace":"user","func":"bad","tiling":"seamless","globals":{},"passes":[{"name":"main","program":"bad","inputs":{},"outputs":{"fragColor":"outputTex"}}]})",
            R"({"format":"noisemaker-portable-effect","version":2,"name":"Bad","namespace":"user","func":"bad","tiling":"approximate","globals":{},"passes":[{"name":"main","program":"bad","inputs":{},"outputs":{"fragColor":"outputTex"}}]})",
            R"({"format":"noisemaker-portable-effect","version":2,"name":"Bad","namespace":"user","func":"bad","tiling":"overlap","loopLevel":"noise","globals":{},"passes":[{"name":"main","program":"bad","inputs":{},"outputs":{"fragColor":"outputTex"}}]})",
            R"({"format":"noisemaker-portable-effect","version":2,"name":"Bad","namespace":"user","func":"bad","tiling":"overlap","samplingRadius":1,"tilingReason":"not allowed","globals":{},"passes":[{"name":"main","program":"bad","inputs":{},"outputs":{"fragColor":"outputTex"}}]})",
            R"({"format":"noisemaker-portable-effect","version":2,"name":"Bad","namespace":"user","func":"bad","tiling":"overlap","samplingRadius":-1,"globals":{},"passes":[{"name":"main","program":"bad","inputs":{},"outputs":{"fragColor":"outputTex"}}]})",
            R"({"format":"noisemaker-portable-effect","version":2,"name":"Bad","namespace":"user","func":"bad","tiling":"overlap","samplingRadius":{},"globals":{},"passes":[{"name":"main","program":"bad","inputs":{},"outputs":{"fragColor":"outputTex"}}]})",
            R"({"format":"noisemaker-portable-effect","version":2,"name":"Bad","namespace":"user","func":"bad","tiling":"overlap","samplingRadius":{"px":2,"param":"r"},"globals":{"r":{"type":"float","default":1}},"passes":[{"name":"main","program":"bad","inputs":{},"outputs":{"fragColor":"outputTex"}}]})",
            R"({"format":"noisemaker-portable-effect","version":2,"name":"Bad","namespace":"user","func":"bad","tiling":"overlap","samplingRadius":{"param":"missing"},"globals":{"r":{"type":"float","default":1}},"passes":[{"name":"main","program":"bad","inputs":{},"outputs":{"fragColor":"outputTex"}}]})",
            R"({"format":"noisemaker-portable-effect","version":2,"name":"Bad","namespace":"user","func":"bad","tiling":"overlap","samplingRadius":{"param":"r","min":5,"max":2},"globals":{"r":{"type":"float","default":1}},"passes":[{"name":"main","program":"bad","inputs":{},"outputs":{"fragColor":"outputTex"}}]})",
            R"({"format":"noisemaker-portable-effect","version":2,"name":"Bad","namespace":"user","func":"bad","tiling":"overlap","samplingRadius":{"max":[]},"globals":{},"passes":[{"name":"main","program":"bad","inputs":{},"outputs":{"fragColor":"outputTex"}}]})",
            R"({"format":"noisemaker-portable-effect","version":2,"name":"Bad","namespace":"user","func":"bad","tiling":"exact","samplingRadius":2,"globals":{},"passes":[{"name":"main","program":"bad","inputs":{},"outputs":{"fragColor":"outputTex"}}]})",
            R"({"format":"noisemaker-portable-effect","version":2,"name":"Bad","namespace":"user","func":"bad","tiling":"exact","tilingReason":"nope","globals":{},"passes":[{"name":"main","program":"bad","inputs":{},"outputs":{"fragColor":"outputTex"}}]})",
            R"({"format":"noisemaker-portable-effect","version":2,"name":"Bad","namespace":"user","func":"bad","tiling":"none","globals":{},"passes":[{"name":"main","program":"bad","inputs":{},"outputs":{"fragColor":"outputTex"}}]})",
            R"({"format":"noisemaker-portable-effect","version":2,"name":"Bad","namespace":"user","func":"bad","tiling":"none","tilingReason":"stateful","samplingRadius":1,"globals":{},"passes":[{"name":"main","program":"bad","inputs":{},"outputs":{"fragColor":"outputTex"}}]})",
            R"({"format":"noisemaker-portable-effect","version":2,"name":"Bad","namespace":"user","func":"bad","samplingRadius":1,"globals":{},"passes":[{"name":"main","program":"bad","inputs":{},"outputs":{"fragColor":"outputTex"}}]})"
        }) {
            const JsObject badDef(libnoisemaker::json::parse(badJson));
            check(!libnoisemaker::validateEffectDefinition(badDef).empty(),
                  "Invalid tiling/samplingRadius declaration is rejected");
        }

        for (const char* badLoopVal : {"periodic", "approximate", "none"}) {
            const std::string json = std::string(R"({"format":"noisemaker-portable-effect","version":2,"name":"BadLoop","namespace":"user","func":"badLoop","loopLevel":")")
                + badLoopVal + R"(","globals":{},"passes":[{"name":"main","program":"badLoop","inputs":{},"outputs":{"fragColor":"outputTex"}}]})";
            const JsObject badLoopLevel(libnoisemaker::json::parse(json));
            check(!libnoisemaker::validateEffectDefinition(badLoopLevel).empty(),
                  "Invalid loopLevel value is rejected");
        }
    }

    // 9. Bundled immutable legacy 1.x edition store routing, isolation, fail-closed errors,
    //    and non-mutating user.* Portable overlay across all three pragma precisions.
    {
        EffectRegistry embeddedReg;
        embeddedReg.loadEmbedded();

        const struct { const char16_t* pragma; const char16_t* expectedEdition; } cases[] = {
            {u"1", u"1.5.48"},
            {u"1.0", u"1.0.359"},
            {u"1.0.353", u"1.0.353"},
        };
        for (const auto& tc : cases) {
            const JsText src = JsText(u"search synth\nshaders ") + tc.pragma + u"\nnoise().write(o0)\nrender(o0)\n";
            const JsObject graph(libnoisemaker::Value(libnoisemaker::compileGraphJson(src, embeddedReg)));
            check(graph.value(JsText(u"shaders")).toString() == JsText(tc.pragma),
                  "compiled legacy graph preserves requested shaders pragma");
            check(graph.value(JsText(u"shadersEdition")).toString() == JsText(tc.expectedEdition),
                  "compiled legacy graph resolves exact immutable edition");
            const JsObject progs = graph.value(JsText(u"programs")).toObject();
            bool hasWgsl = false;
            for (auto it = progs.constBegin(); it != progs.constEnd(); ++it) {
                if (it.value().toObject().value(JsText(u"wgsl")).isString()
                    && !it.value().toObject().value(JsText(u"wgsl")).toString().isEmpty()) {
                    hasWgsl = true;
                }
            }
            check(hasWgsl, "compiled legacy graph attaches immutable legacy 1.x WGSL source");
            const JsText points = JsText(u"search synth, render\nshaders ") + tc.pragma +
                                  u"\nnoise().pointsRender(viewMode: perspective).write(o0)";
            const JsObject draws(libnoisemaker::Value(libnoisemaker::compileGraphJson(points, embeddedReg)));
            const JsObject programs = draws.value(u"programs").toObject();
            JsList names;
            for (auto it = programs.constBegin(); it != programs.constEnd(); ++it) {
                if (it.key().startsWith(JsText(u"node_1_"))) names.append(it.key());
            }
            check(names == JsList{u"node_1_blend", u"node_1_copy", u"node_1_deposit", u"node_1_diffuse",
                                          u"node_1_deposit__VIEW_MODE_0", u"node_1_deposit__VIEW_MODE_1",
                                          u"node_1_deposit__VIEW_MODE_2"},
                  "legacy graph keeps bundle program order independently of draw order");
        }

        // Different immutable legacy editions emit distinct edition-pinned WGSL bytes (synth.roll).
        {
            const JsObject g1(libnoisemaker::Value(libnoisemaker::compileGraphJson(
                u"search synth\nshaders 1\nroll().write(o0)\nrender(o0)\n", embeddedReg)));
            const JsObject g353(libnoisemaker::Value(libnoisemaker::compileGraphJson(
                u"search synth\nshaders 1.0.353\nroll().write(o0)\nrender(o0)\n", embeddedReg)));
            // The copy program is identical across editions. Compare the roll program itself.
            const auto rollWgsl = [](const JsObject& graph) {
                return graph.value(u"programs").toObject().value(u"node_0_roll").toObject().value(u"wgsl").toString();
            };
            const JsText w1 = rollWgsl(g1);
            const JsText w353 = rollWgsl(g353);
            check(!w1.isEmpty() && !w353.isEmpty() && w1 != w353,
                  "shaders 1 (1.5.48) and shaders 1.0.353 emit distinct immutable WGSL bytes for synth.roll");
        }

        // Unbundled editions and disabled store fail closed with ERR_UNSUPPORTED_SHADERS_EDITION.
        for (const char16_t* unbundled : {u"1.0.352", u"1.99"}) {
            bool threw = false;
            JsText code;
            try {
                const JsText src = JsText(u"search synth\nshaders ") + unbundled + u"\nnoise().write(o0)\nrender(o0)\n";
                (void)libnoisemaker::compileGraphJson(src, embeddedReg);
            } catch (const libnoisemaker::CompilationError& err) {
                threw = true;
                code = err.code();
            }
            check(threw && code == JsText(u"ERR_UNSUPPORTED_SHADERS_EDITION"),
                  "unbundled legacy shaders edition fails closed with ERR_UNSUPPORTED_SHADERS_EDITION");
        }
        {
            libnoisemaker::Object opts;
            opts.set(u"legacy1xStore", libnoisemaker::Value(false));
            bool threw = false;
            JsText code;
            try {
                (void)libnoisemaker::compileGraphJson(u"search synth\nshaders 1\nnoise().write(o0)\nrender(o0)\n",
                                                      embeddedReg, opts);
            } catch (const libnoisemaker::CompilationError& err) {
                threw = true;
                code = err.code();
            }
            check(threw && code == JsText(u"ERR_UNSUPPORTED_SHADERS_EDITION"),
                  "legacy1xStore=false fails closed with ERR_UNSUPPORTED_SHADERS_EDITION");
        }

        // Caller-registered user.* Portable v2 effect compiles under all three legacy pragma
        // precisions without mutating the cached immutable legacy 1.x edition or embedded registry.
        EffectRegistry callerReg = embeddedReg;
        JsObject userDefs;
        userDefs.insert(JsText(u"user/customTint"), JsValue(libnoisemaker::json::parse(R"({
          "format": "noisemaker-portable-effect",
          "version": 2,
          "name": "CustomTint",
          "namespace": "user",
          "func": "customTint",
          "globals": {
            "mode": { "type": "int", "default": 0, "choices": { "warm": 0, "cool": 1 }, "uniform": "mode" }
          },
          "shaders": {
            "tint": {
              "wgsl": "@fragment fn main() -> @location(0) vec4<f32> { return vec4<f32>(1.0); }"
            }
          },
          "passes": [
            { "name": "tint", "program": "tint", "inputs": { "inputTex": "inputTex" }, "outputs": { "fragColor": "outputTex" } }
          ]
        })")));
        callerReg.loadDefinitions(userDefs.raw());

        for (const auto& tc : cases) {
            const JsText src = JsText(u"search synth, user\nshaders ") + tc.pragma
                + u"\nnoise().customTint(mode: cool).write(o0)\nrender(o0)\n";
            const JsObject graph(libnoisemaker::Value(libnoisemaker::compileGraphJson(src, callerReg)));
            check(graph.value(JsText(u"shadersEdition")).toString() == JsText(tc.expectedEdition),
                  "caller user.* effect compiles with legacy 1.x edition");
            bool foundUserPass = false;
            for (const JsValue& pv : graph.value(JsText(u"passes")).toArray()) {
                if (pv.toObject().value(JsText(u"effectKey")).toString() == JsText(u"user.customTint")) {
                    foundUserPass = true;
                }
            }
            check(foundUserPass, "legacy 1.x graph includes overlaid user.customTint pass");
            check(!libnoisemaker::getLegacy1xEdition(JsText(tc.pragma)).registry.hasEffect(JsText(u"user.customTint")),
                  "cached immutable legacy 1.x edition is never mutated by caller user.* overlay");
        }
        check(!embeddedReg.hasEffect(JsText(u"user.customTint")),
              "embedded registry is never mutated by caller user.* overlay");
    }

    // 10. 2.x particle cooperating-group isolation: multi-instance flow() driven by noise()
    //     and multi-instance pointsRender() isolate private globals (global_flow_base_color,
    //     global_points_trail) while sharing global_{xyz,vel,rgba}; legacy shaders 1 preserves sharing.
    {
        EffectRegistry embeddedReg;
        embeddedReg.loadEmbedded();

        const JsText src2x = JsText(
            u"search synth, points, render\n"
            u"noise().pointsEmit().flow().flow().pointsRender().pointsRender().write(o0)\n"
            u"render(o0)\n");
        const JsObject g2x(libnoisemaker::Value(libnoisemaker::compileGraphJson(src2x, embeddedReg)));
        JsList flowBaseColors;
        JsList trailTextures;
        JsSet<JsText> sharedXyz;
        for (const JsValue& pv : g2x.value(JsText(u"passes")).toArray()) {
            const JsObject p = pv.toObject();
            const JsText func = p.value(JsText(u"effectFunc")).toString();
            const JsObject inputs = p.value(JsText(u"inputs")).toObject();
            const JsObject outputs = p.value(JsText(u"outputs")).toObject();
            for (auto it = inputs.constBegin(); it != inputs.constEnd(); ++it) {
                const JsText v = it.value().toString();
                if (v.startsWith(JsText(u"global_xyz_"))) sharedXyz.insert(v);
                if (func == JsText(u"flow") && v.startsWith(JsText(u"global_flow_base_color_"))) {
                    if (!flowBaseColors.contains(v)) flowBaseColors.append(v);
                }
                if (func == JsText(u"pointsRender") && v.startsWith(JsText(u"global_points_trail_"))) {
                    if (!trailTextures.contains(v)) trailTextures.append(v);
                }
            }
            for (auto it = outputs.constBegin(); it != outputs.constEnd(); ++it) {
                const JsText v = it.value().toString();
                if (v.startsWith(JsText(u"global_xyz_"))) sharedXyz.insert(v);
                if (func == JsText(u"flow") && v.startsWith(JsText(u"global_flow_base_color_"))) {
                    if (!flowBaseColors.contains(v)) flowBaseColors.append(v);
                }
                if (func == JsText(u"pointsRender") && v.startsWith(JsText(u"global_points_trail_"))) {
                    if (!trailTextures.contains(v)) trailTextures.append(v);
                }
            }
        }
        check(sharedXyz.size() == 1, "2.x cooperating particle pipeline shares global_xyz across emitter/flow/render");
        check(flowBaseColors.size() == 2,
              "2.x multi-instance flow() isolates global_flow_base_color per instance");
        check(trailTextures.size() == 2,
              "2.x multi-instance pointsRender() isolates global_points_trail per instance");

        // Under shaders 1, legacy behavior still shares global_flow_base_color / global_points_trail on particle pipeline.
        const JsText src1x = JsText(
            u"search synth, points, render\n"
            u"shaders 1\n"
            u"noise().pointsEmit().flow().flow().pointsRender().pointsRender().write(o0)\n"
            u"render(o0)\n");
        const JsObject g1x(libnoisemaker::Value(libnoisemaker::compileGraphJson(src1x, embeddedReg)));
        JsSet<JsText> legFlowBase;
        for (const JsValue& pv : g1x.value(JsText(u"passes")).toArray()) {
            const JsObject outputs = pv.toObject().value(JsText(u"outputs")).toObject();
            for (auto it = outputs.constBegin(); it != outputs.constEnd(); ++it) {
                const JsText v = it.value().toString();
                if (v.startsWith(JsText(u"global_flow_base_color_"))) legFlowBase.insert(v);
            }
        }
        check(legFlowBase.size() == 1, "shaders 1 preserves legacy particle-pipeline sharing of global_flow_base_color");
    }

    // 11. uniformSpecs emits type + choice-int legacyRound in BOTH 2.x and shaders 1.
    {
        EffectRegistry choiceReg;
        JsObject defs;
        defs.insert(JsText(u"synth/choiceProbe"), JsValue(libnoisemaker::json::parse(R"({
          "name": "ChoiceProbe",
          "namespace": "synth",
          "func": "choiceProbe",
          "starter": true,
          "globals": {
            "count": { "type": "int", "default": 4, "min": 1, "max": 16, "uniform": "count" },
            "mode": { "type": "int", "default": 0, "choices": { "a": 0, "b": 1 }, "uniform": "mode" },
            "blend": { "type": "int", "default": 0, "choices": { "add": 0, "mix": 1 }, "uniform": "blend" }
          },
          "passes": [
            { "name": "p0", "program": "p0", "inputs": {}, "outputs": { "fragColor": "outputTex" },
              "conditions": { "runIf": [{ "uniform": "blend", "equals": 1 }] } }
          ]
        })")));
        choiceReg.loadDefinitions(defs.raw());

        for (const char16_t* pragma : {u"", u"shaders 1\n"}) {
            const JsText src = JsText(u"search synth\n") + pragma + u"choiceProbe().write(o0)\nrender(o0)\n";
            const JsObject val = libnoisemaker::validate(parseSrc(src), choiceReg);
            const auto exp = libnoisemaker::expand(val, choiceReg);
            check(!exp.passes.isEmpty(), "choiceProbe expanded");
            if (!exp.passes.isEmpty()) {
                const JsObject specs = exp.passes[0].uniformSpecs;
                const bool legacy = JsText(pragma) == JsText(u"shaders 1\n");
                check(specs.value(JsText(u"count")).toObject().value(JsText(u"type")).toString() == JsText(u"int"),
                      "uniformSpecs emits type:'int' for non-choice int in both 2.x and 1.x");
                const JsObject mode = specs.value(JsText(u"mode")).toObject();
                check(mode.value(JsText(u"type")).toString() == (legacy ? JsText() : JsText(u"int"))
                          && !mode.value(JsText(u"legacyRound")).toBool(false),
                      "uniformSpecs types a non-conditional choice-int in 2.x only, without legacyRound");
                check(specs.value(JsText(u"blend")).toObject().value(JsText(u"type")).toString() == JsText(u"int")
                          && specs.value(JsText(u"blend")).toObject().value(JsText(u"legacyRound")).toBool(false),
                      "uniformSpecs emits choice-int legacyRound:true when conditional in both editions");
            }
        }
    }

    // 12. Portable v2 object-keyed passes, capabilities/includes/inputColor, unset rules,
    //     ui.control:"surface" guard, cooperatingGroups grammar, and starterInputSentinels parity.
    {
        const auto validPkg = libnoisemaker::json::parse(R"({
          "format": "noisemaker-portable-effect",
          "version": 2,
          "name": "SurfacePkg",
          "namespace": "user",
          "func": "surfacePkg",
          "feature": "gltf",
          "includes": ["shared/hash.glsl"],
          "capabilities": [],
          "cooperatingGroups": [
            { "group": "bus_a", "role": "owner", "resources": { "global_bus": "write" } }
          ],
          "globals": {
            "blendTex": { "type": "surface", "default": "none", "unset": "black", "ui": { "label": "Blend", "control": "surface" } },
            "chainTex": { "type": "surface", "default": "inputTex", "unset": "chain" },
            "flagTex": { "type": "surface", "default": "none", "colorModeUniform": "useTex", "unset": "chain" },
            "namedTex": { "type": "surface", "default": "tex0", "unset": "named" }
          },
          "passes": {
            "main": { "program": "main", "inputs": { "src": "inputColor" }, "outputs": { "fragColor": "outputTex" } }
          }
        })");
        const auto errs = libnoisemaker::validateEffectDefinition(validPkg);
        check(errs.empty(), "Portable v2 object-keyed passes/capabilities/includes/inputColor/unset/cooperatingGroups validates cleanly");

        const char* badCases[] = {
            R"({"format":"noisemaker-portable-effect","version":2,"name":"B","globals":{"x":{"type":"float","default":0,"ui":{"control":"surface"}}},"passes":[{"program":"p"}]})",
            R"({"format":"noisemaker-portable-effect","version":2,"name":"B","globals":{"x":{"type":"float","default":0,"unset":"black"}},"passes":[{"program":"p"}]})",
            R"({"format":"noisemaker-portable-effect","version":2,"name":"B","globals":{"t":{"type":"surface","default":"none","unset":"transparent"}},"passes":[{"program":"p"}]})",
            R"({"format":"noisemaker-portable-effect","version":2,"name":"B","globals":{"t":{"type":"surface","default":"none","unset":"named"}},"passes":[{"program":"p"}]})",
            R"({"format":"noisemaker-portable-effect","version":2,"name":"B","globals":{"t":{"type":"surface","default":"tex0","unset":"black"}},"passes":[{"program":"p"}]})",
            R"({"format":"noisemaker-portable-effect","version":2,"name":"B","globals":{"t":{"type":"surface","default":"none","unset":"chain"}},"passes":[{"program":"p"}]})",
            R"({"format":"noisemaker-portable-effect","version":2,"name":"B","cooperatingGroups":[],"passes":[{"program":"p"}]})",
            R"({"format":"noisemaker-portable-effect","version":2,"name":"B","cooperatingGroups":[{"group":"1bad","role":"owner","resources":{"global_x":"write"}}],"passes":[{"program":"p"}]})",
            R"({"format":"noisemaker-portable-effect","version":2,"name":"B","cooperatingGroups":[{"group":"g","role":"owner","resources":{"global_a":"write"}},{"group":"g","role":"reader","resources":{"global_b":"read"}}],"passes":[{"program":"p"}]})",
            R"({"format":"noisemaker-portable-effect","version":2,"name":"B","cooperatingGroups":[{"group":"g","role":"owner","resources":{"local_x":"write"}}],"passes":[{"program":"p"}]})",
            R"({"format":"noisemaker-portable-effect","version":2,"name":"B","cooperatingGroups":[{"group":"g","role":"owner","resources":{"global_x":"owner"}}],"passes":[{"program":"p"}]})"
        };
        for (const char* raw : badCases) {
            check(!libnoisemaker::validateEffectDefinition(libnoisemaker::json::parse(raw)).empty(),
                  "invalid unset / ui.control:surface / cooperatingGroups declaration must be refused");
        }

        for (const char* sentinel : {"inputGeo", "inputXyz", "inputVel", "inputRgba", "o2", "o7"}) {
            EffectRegistry probeReg;
            JsObject defs;
            const std::string raw = std::string(R"({"name":"NonStarter","namespace":"user","func":"nonStarter","passes":{"main":{"program":"p","inputs":{"a":")")
                + sentinel + R"("}}}})";
            defs.insert(JsText(u"user/nonStarter"), JsValue(libnoisemaker::json::parse(raw)));
            probeReg.loadDefinitions(defs.raw());
            check(!probeReg.isStarterOp(JsText(u"user.nonStarter")),
                  "pass consuming full starter sentinel set is classified as non-starter");
        }
    }

    if (g_failures > 0) {
        std::printf("TOTAL FAILURES: %d\n", g_failures);
        return 1;
    }
    std::printf("ALL 2.x CONTRACT CHECKS PASSED\n");
    return 0;
}
