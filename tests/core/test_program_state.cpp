#include "core/catalog/legacy_1x.h"
#include "core/edit/program_state/program_state.h"
#include "core/graph/dsl_compiler.h"
#include "core/js/js_syntax.h"
#include "core/lang/discrete_int.h"

#include <cmath>
#include <cstdio>
#include <limits>
#include <memory>
#include <stdexcept>
#include <vector>

namespace {

int failures = 0;

void check(bool condition, const char* message) {
    if (!condition) {
        std::fprintf(stderr, "FAIL: %s\n", message);
        ++failures;
    }
}

void test_reassigned_callback_registers_twice() {
    libnoisemaker::EffectRegistry registry;
    libnoisemaker::ProgramState<> state(registry);
    std::vector<int> calls;
    libnoisemaker::ProgramStateCore::Listener callback = [&](libnoisemaker::ProgramStateCore&, const libnoisemaker::Value&) { calls.push_back(1); };
    const auto first = state.on(u"change", callback);
    callback = [&](libnoisemaker::ProgramStateCore&, const libnoisemaker::Value&) { calls.push_back(2); };
    const auto second = state.on(u"change", callback);
    state.emit(u"change");
    check(first != second, "reassigned callback receives a new registration ID");
    check(calls == std::vector<int>({1, 2}), "reassigned callback invokes both registrations");
}

void test_once_registration_can_be_removed_by_id() {
    libnoisemaker::EffectRegistry registry;
    libnoisemaker::ProgramState<> state(registry);
    int calls = 0;
    const auto id = state.once(u"change", [&](libnoisemaker::ProgramStateCore&, const libnoisemaker::Value&) { ++calls; });
    state.off(u"change", id);
    state.emit(u"change");
    check(calls == 0, "off removes a once registration by its returned ID");
}

void test_runtime_error_does_not_stop_dispatch() {
    libnoisemaker::EffectRegistry registry;
    libnoisemaker::ProgramState<> state(registry);
    int later_calls = 0;
    int error_logs = 0;
    libnoisemaker::set_program_state_console([&](const libnoisemaker::JsString& level, const std::vector<libnoisemaker::Value>&) {
        if (level == u"error") ++error_logs;
    });
    state.on(u"change", [](libnoisemaker::ProgramStateCore&, const libnoisemaker::Value&) { throw std::runtime_error("listener failure"); });
    state.on(u"change", [&](libnoisemaker::ProgramStateCore&, const libnoisemaker::Value&) { ++later_calls; });
    bool escaped = false;
    try { state.emit(u"change"); }
    catch (const std::runtime_error&) { escaped = true; }
    libnoisemaker::set_program_state_console({});
    check(!escaped, "runtime error from listener does not escape emit");
    check(later_calls == 1, "runtime error does not stop later listeners");
    check(error_logs == 1, "runtime error is logged once");
}

void test_validate_value_negative_zero_and_unicode_hex() {
    libnoisemaker::EffectRegistry registry;
    registry.loadEmbedded();
    libnoisemaker::ProgramState<> state(registry);

    state.from_dsl(u"search synth\nsolid().write(o0)\nrender(o0)\n");
    state.set_value(u"step_0", u"color",
                    libnoisemaker::Value(libnoisemaker::Array{
                        libnoisemaker::Value(u"-0"),
                        libnoisemaker::Value(0.5),
                        libnoisemaker::Value(u"-0.0"),
                    }));
    const libnoisemaker::Value colorVal = state.get_value(u"step_0", u"color");
    check(colorVal.is_array() && colorVal.as_array().size() == 3, "color array validated to length 3");
    if (colorVal.is_array() && colorVal.as_array().size() == 3) {
        const double c0 = colorVal.as_array()[0].as_number();
        const double c1 = colorVal.as_array()[1].as_number();
        const double c2 = colorVal.as_array()[2].as_number();
        check(c0 == 0.0 && std::signbit(c0), "color component \"-0\" keeps its sign");
        check(c1 == 0.5, "color component 0.5 preserved");
        check(c2 == 0.0 && std::signbit(c2), "color component \"-0.0\" keeps its sign");
    }

    state.set_value(u"step_0", u"color", libnoisemaker::Value(u"#\u00a0f\u00a0f\u00a0f"));
    const libnoisemaker::Value hexVal = state.get_value(u"step_0", u"color");
    check(hexVal.is_array() && hexVal.as_array().size() == 3, "unicode-whitespace hex color validated to length 3");
    if (hexVal.is_array() && hexVal.as_array().size() == 3) {
        for (std::size_t i = 0; i < 3; ++i) {
            const double ch = hexVal.as_array()[i].as_number();
            check(ch == 0.5, "invalid hex with embedded NBSP falls back to the default color");
        }
    }

    state.from_dsl(u"search synth\nmedia().write(o0)\nrender(o0)\n");
    state.set_value(u"step_0", u"imageSize",
                    libnoisemaker::Value(libnoisemaker::Array{
                        libnoisemaker::Value(u"-0"),
                        libnoisemaker::Value(-0.0),
                    }));
    const libnoisemaker::Value vec2Val = state.get_value(u"step_0", u"imageSize");
    check(vec2Val.is_array() && vec2Val.as_array().size() == 2, "vec2 array validated to length 2");
    if (vec2Val.is_array() && vec2Val.as_array().size() == 2) {
        const double v0 = vec2Val.as_array()[0].as_number();
        const double v1 = vec2Val.as_array()[1].as_number();
        check(v0 == 0.0 && std::signbit(v0), "vec2 component \"-0\" keeps its sign");
        check(v1 == 0.0 && std::signbit(v1), "vec2 component -0.0 keeps its sign");
    }
}

void test_pinned_draw_keeps_its_value_across_seed_changes() {
    libnoisemaker::EffectRegistry registry;
    registry.loadEmbedded();
    libnoisemaker::ProgramState<> state(registry, libnoisemaker::MockHost{});
    const libnoisemaker::JsString source =
        u"search synth\nseed 7\nnoise(scaleY: rand(min: 1, max: 10)).write(o0)";
    state.renderer_mut()->set_dsl_value(libnoisemaker::Value(source));
    state.from_dsl(source);
    const auto scale = [&] { return state.get_value(u"step_0", u"scaleY").as_number(); };
    check(state.get_seed().as_number() == 7 && scale() == 9.735397398471832,
          "the program seed determines the first draw");
    state.pin(u"step_0", u"scaleY");
    state.set_seed(libnoisemaker::Value(8.0));
    check(state.get_seed().as_number() == 8 && scale() == 9.735397398471832,
          "the pinned draw survives the program seed change");
    check(state.to_dsl().find(u"rand(min: 1, max: 10, seed: 627545671)") != libnoisemaker::JsString::npos,
          "the DSL preserves the draw seed");
    state.unpin(u"step_0", u"scaleY");
    check(scale() == 5.552167356014252 && state.to_dsl().find(u"seed:") == libnoisemaker::JsString::npos,
          "the unpinned draw follows the new program seed");
}

void test_legacy_edition_is_scoped_to_the_program() {
    libnoisemaker::EffectRegistry registry;
    registry.loadEmbedded();
    libnoisemaker::MockHost host;
    const auto& edition = libnoisemaker::getLegacy1xEdition(libnoisemaker::JsText(u"1"));
    host.legacy_editions[u"1"] = std::make_shared<libnoisemaker::EffectRegistry>(
        libnoisemaker::buildLegacy1xRegistryWithUserOverlay(edition, registry));
    libnoisemaker::ProgramState<> state(registry, std::move(host));
    const auto load = [&](const libnoisemaker::JsString& source) {
        state.renderer_mut()->set_dsl_value(libnoisemaker::Value(source));
        state.from_dsl(source);
    };
    load(u"search classicNoisedeck\nshaders 1\ncaustic(seed: 7).write(o0)\nrender(o0)");
    const auto seed = state.get_value(u"step_0", u"seed");
    check(seed.is_number() && seed.as_number() == 7, "the host edition supplies the legacy step");
    check(!registry.hasEffect(libnoisemaker::JsText(u"classicNoisedeck.caustic")),
          "loading a legacy program leaves the current registry unchanged");
    load(u"search synth\nnoise(scaleY: 3).write(o0)\nrender(o0)");
    const auto scale = state.get_value(u"step_0", u"scaleY");
    check(scale.is_number() && scale.as_number() == 3, "a current program can replace the legacy program");
}

void test_integer_frame_values() {
    using namespace libnoisemaker;
    const Value max(10);
    check(!coerceDiscreteInt(kDiscreteIntLimit, Value(), max).ok, "authored numbers check precision before clamping");
    check(!coerceDiscreteInt(kDiscreteIntLimit, Value(), Value(), true).ok, "a frame cannot upload an inexact integer");
    check(!coerceDiscreteInt(std::numeric_limits<double>::infinity(), Value(), max, true).ok, "frames require finite values");
    const auto clamped = coerceDiscreteInt(-kDiscreteIntLimit, Value(-10), Value(), true);
    check(clamped.ok && clamped.value == -10, "frame values check precision after clamping");
    Object globals;
    globals.set(u"frame", Value(3));
    globals.set(u"time", Value(0));
    globals.set(u"seed", Value(8));
    const auto read = [&](const JsString& source) { return js::evaluateFrameNumber(source, globals, 5); };
    check(read(u"frame + 0.5") == 3.5 && read(u"seed + 1") == 9, "live state overrides the call seed");
    check(read(u"Math.sin(time) * 4 + 5") == 5 && read(u"Math.cos(time)") == 1, "numeric frame functions");
    check(read(u"Math.round(-2.5) + Math.abs(+2)") == 0 && read(u"Math.ceil(1.2) - Math.floor(0.7)") == 2,
          "math and unary operators preserve JavaScript rounding");
    check(read(u"(2 ** 4) / 2 % 3") == 2, "frame arithmetic uses expression precedence");
    bool refused = false;
    try { (void)read(u"Math.random()"); } catch (const JsError&) { refused = true; }
    check(refused, "unsupported function calls cannot run");

    EffectRegistry registry;
    registry.loadEmbedded();
    MockHost host;
    const JsString source = u"search synth, filter\nseed 5\nsolid().seamless(repeat: () => seed + 1).write(o0)\nrender(o0)";
    host.set_dsl_value(Value(source));
    host.pipeline.emplace();
    host.pipeline->graph = Value(compileGraphJson(source, registry));
    ProgramState<> state(registry, std::move(host));
    state.from_dsl(source);
    state.apply_to_pipeline();
    bool found = false;
    for (const auto& pass : *state.renderer_mut()->graph_passes()) {
        const auto repeat = jsv::get_opt(jsv::get_opt(pass, u"uniforms"), u"repeat");
        const auto fn = jsv::get_opt(repeat, u"fn");
        if (!fn.is_function()) continue;
        const auto seed = jsv::get_opt(repeat, kIntegerCallSeed);
        found = seed.is_number() && js::evaluateFrameNumber(fn.as_string(), Object{}, seed.as_number()) == 6;
    }
    check(found, "the step preserves its compiled expression and call seed");
}

void test_convert_parameter_for_uniform_discrete_int() {
    libnoisemaker::Object specObj;
    specObj.set(u"type", libnoisemaker::Value(u"int"));
    specObj.set(u"min", libnoisemaker::Value(-10.0));
    specObj.set(u"max", libnoisemaker::Value(10.0));
    const libnoisemaker::Value spec(std::move(specObj));
    const libnoisemaker::Value emptyEnums(libnoisemaker::Object{});

    // Rounding (ties toward +Infinity), -0 canonicalization, clamping, bool & string admission.
    check(libnoisemaker::convert_parameter_for_uniform(libnoisemaker::Value(2.5), spec, emptyEnums).as_number() == 3.0,
          "int uniform rounds +2.5 toward +Infinity");
    check(libnoisemaker::convert_parameter_for_uniform(libnoisemaker::Value(-2.5), spec, emptyEnums).as_number() == -2.0,
          "int uniform rounds -2.5 toward +Infinity");
    const double negZero = libnoisemaker::convert_parameter_for_uniform(libnoisemaker::Value(-0.4), spec, emptyEnums).as_number();
    check(negZero == 0.0 && !std::signbit(negZero), "int uniform canonicalizes -0 to +0");
    check(libnoisemaker::convert_parameter_for_uniform(libnoisemaker::Value(42.0), spec, emptyEnums).as_number() == 10.0,
          "int uniform clamps above max");
    check(libnoisemaker::convert_parameter_for_uniform(libnoisemaker::Value(-42.0), spec, emptyEnums).as_number() == -10.0,
          "int uniform clamps below min");
    check(libnoisemaker::convert_parameter_for_uniform(libnoisemaker::Value(true), spec, emptyEnums).as_number() == 1.0,
          "int uniform converts true to 1");
    check(libnoisemaker::convert_parameter_for_uniform(libnoisemaker::Value(false), spec, emptyEnums).as_number() == 0.0,
          "int uniform converts false to 0");
    check(libnoisemaker::convert_parameter_for_uniform(libnoisemaker::Value(u" 3.5 "), spec, emptyEnums).as_number() == 4.0,
          "int uniform converts numeric string");

    // Non-finite, out-of-f32-exact-range (|raw| >= 2^24), and malformed strings throw RangeError.
    const std::vector<libnoisemaker::Value> invalid{
        libnoisemaker::Value(std::numeric_limits<double>::quiet_NaN()),
        libnoisemaker::Value(std::numeric_limits<double>::infinity()),
        libnoisemaker::Value(-std::numeric_limits<double>::infinity()),
        libnoisemaker::Value(16777216.0),
        libnoisemaker::Value(-16777216.0),
        libnoisemaker::Value(16777215.5),
        libnoisemaker::Value(u""),
        libnoisemaker::Value(u"   "),
        libnoisemaker::Value(u"12px"),
    };
    for (const auto& bad : invalid) {
        bool threw = false;
        try {
            (void)libnoisemaker::convert_parameter_for_uniform(bad, spec, emptyEnums);
        } catch (const libnoisemaker::JsError& e) {
            threw = (e.name() == u"RangeError");
        }
        check(threw, "int uniform rejects non-finite, out-of-precision, and invalid values with RangeError");
    }
}

}  // namespace

int main() {
    test_reassigned_callback_registers_twice();
    test_once_registration_can_be_removed_by_id();
    test_runtime_error_does_not_stop_dispatch();
    test_validate_value_negative_zero_and_unicode_hex();
    test_pinned_draw_keeps_its_value_across_seed_changes();
    test_legacy_edition_is_scoped_to_the_program();
    test_integer_frame_values();
    test_convert_parameter_for_uniform_discrete_int();
    if (failures) return 1;
    std::puts("PASS: ProgramState event listeners");
    return 0;
}
