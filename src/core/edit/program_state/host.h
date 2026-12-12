#pragma once

#include "core/edit/jsv.h"

#include <map>
#include <memory>
#include <optional>
#include <vector>

namespace libnoisemaker {

class EffectRegistry;

enum class MockConvert { Canvas, Passthrough, Absent };

struct MockMethods {
    bool broadcast_chain_scoped_param = true;
    bool check_async_regen = true;
    bool recreate_textures = true;
    bool collect_default_uniforms = true;
    bool set_uniform = true;
    bool mark_edit = true;
    bool state_id_of = true;

    static MockMethods all() { return {}; }
    static MockMethods none() { return {false, false, false, false, false, false, false}; }
    static MockMethods from_names(const std::vector<JsString>& names);
};

struct MockPipeline {
    Value graph;
    MockMethods methods;
    std::vector<Value> calls;
};

class ProgramHost {
public:
    virtual ~ProgramHost() = default;
    virtual JsString dsl() const = 0;
    // The renderer's currentDsl verbatim: the reference stores whatever a
    // deserialize() gave it, so it can hold a non-string program.
    virtual Value dsl_value() const = 0;
    virtual void set_dsl_value(const Value& value) = 0;
    virtual Value enum_tree() const = 0;
    virtual bool has_converter() const = 0;
    virtual Value convert_parameter_for_uniform(const Value& value, const Value& spec) const = 0;
    virtual std::vector<Value>* graph_passes() = 0;
    virtual const MockMethods* method_presence() const = 0;
    virtual void broadcast_chain_scoped_param(std::size_t pass_index, const JsString& uniform,
                                              const JsString& scoped) = 0;
    virtual void check_async_regen(const Value& node_id, const Value& effect_key,
                                   const Object& step_values) = 0;
    virtual Object collect_default_uniforms() = 0;
    virtual void recreate_textures(const Object& uniforms) = 0;
    virtual void set_uniform(const JsString& name, const Value& value) = 0;
    // The pipeline's markEdit(): a paused render after an edit steps a
    // simulation once.
    virtual void mark_edit() {}
    // The pipeline's stateIdOf(): the name a node's state is stored under.
    virtual Value state_id_of(const JsString& node_id) const { return Value(node_id); }
    // The registry of the 1.x shader edition that the host loaded for a
    // `shaders` directive, or null: the program then uses the 2.x registry.
    virtual EffectRegistry* legacy_registry(const JsString&) { return nullptr; }
};

// A data-only renderer used by the parity runner and CPU consumers.
class MockHost final : public ProgramHost {
public:
    // The mock renderer starts with an empty currentDsl string.
    Value current_dsl_value = Value(JsString());
    Value enums;
    MockConvert convert = MockConvert::Canvas;
    std::optional<MockPipeline> pipeline;
    // The 1.x shader editions the renderer loaded, by directive version.
    std::map<JsString, std::shared_ptr<EffectRegistry>> legacy_editions;

    JsString dsl() const override { return current_dsl_value.is_string() ? current_dsl_value.as_string() : JsString(); }
    Value dsl_value() const override { return current_dsl_value; }
    void set_dsl_value(const Value& value) override { current_dsl_value = value; }
    Value enum_tree() const override { return enums; }
    bool has_converter() const override { return convert != MockConvert::Absent; }
    Value convert_parameter_for_uniform(const Value& value, const Value& spec) const override;
    std::vector<Value>* graph_passes() override;
    const MockMethods* method_presence() const override;
    void broadcast_chain_scoped_param(std::size_t pass_index, const JsString& uniform,
                                      const JsString& scoped) override;
    void check_async_regen(const Value& node_id, const Value& effect_key,
                           const Object& step_values) override;
    Object collect_default_uniforms() override;
    void recreate_textures(const Object& uniforms) override;
    void set_uniform(const JsString& name, const Value& value) override;
    void mark_edit() override;
    Value state_id_of(const JsString& node_id) const override;
    EffectRegistry* legacy_registry(const JsString& version) override;
    std::vector<Value> take_calls();
};

Value resolve_enum_value(const Value& path, const Value& enums);
double parse_js_float_value(const Value& value);
double parse_js_int_value(const Value& value, int radix = 10);
// A number as it is, the parsed start of any other value, or NaN.
double parse_float_safely(const Value& value);
// The RGB components of "#RGB", "#RGBA", "#RRGGBB" or "#RRGGBBAA".
std::optional<Array> parse_hex_rgb(const Value& value);
// The number that an integer parameter reads from a value: a boolean, a
// number or a string that is all one number. NaN for anything else.
double discrete_int_input(const Value& value);
Value convert_parameter_for_uniform(const Value& value, const Value& spec, const Value& enums);
// The page renderer's _enums: mergeIntoEnums of effect choices (registered
// as <namespace>.<func>.<param>.<choice>) into the standard tree (a leaf, an
// object with a type, replaces what it lands on; other objects merge). The
// page loads effects on demand, so its tree holds the choices of the effects
// it has loaded so far. With effects ("<namespace>.<func>" keys), the tree
// holds those effects' choices, as a fresh page that loaded one program
// does; without, every catalog effect's.
Value renderer_enum_tree(const EffectRegistry& registry, const std::vector<JsString>* effects = nullptr);
bool write_uniform_aliases(Value& pass, const JsString& param_name,
                           const Value& uniform_name, const Value& value);

}  // namespace libnoisemaker
