#pragma once
#include "core/edit/jsv.h"
#include "core/lang/effect_registry.h"
#include <cstddef>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>

namespace libnoisemaker {
// The positionals and keywords that an edited step's call is written with.
struct SourceCallEdit {
    Value args;
    Value kwargs;
};
struct UnparseOptions {
    Value enums;
    Value omit_search_directive;
    Value multiline_kwargs;
    Value indent;
    Value specs;
    Value schema_specs;
    Value lookup_spec;
    Value custom_formatter_spec;
    const EffectRegistry* registry = nullptr;
    std::function<Value(const Value&, const Value&)> get_effect_def;
    std::function<Value(const Value&, const Value&)> custom_formatter;
    std::function<Value(const Value&)> format_temp;
    // The lets declared before the text being written.
    std::set<JsString> visible_lets;
    // Write each use of a let by name. Unset: when the program draws.
    std::optional<bool> keep_let_names;
    // Call arguments are parser nodes, not compiled values.
    bool let_arguments = false;
    // Edits of calls written from their parser nodes, by node identity.
    std::shared_ptr<const std::map<std::size_t, SourceCallEdit>> source_call_edits;
    static UnparseOptions from_value(const Value& source, const EffectRegistry* registry = nullptr);
};
JsString format_lossless_number(double value);
Value format_value(const Value& value, const Value& spec = Value(),
                   const UnparseOptions& options = {}, const Value& source_form = Value());
JsString unparse_call(const Value& call, const UnparseOptions& options = {});
JsString unparse_chain(const Value& chain, const UnparseOptions& options = {});
Value format_let_expr(const Value& expr, const UnparseOptions& options = {}, const Value& spec = Value());
Value normalised_enums(const Value& enums, const EffectRegistry& registry);
JsString unparse(const Value& compiled, const Value& overrides,
                 const UnparseOptions& options, const EffectRegistry& registry);
JsString apply_parameter_updates(const JsString& dsl, const Value& compiled,
                                  const Value& updates, const EffectRegistry& registry);
}
