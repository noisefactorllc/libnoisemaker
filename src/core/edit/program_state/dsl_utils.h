#pragma once

#include "core/lang/effect_registry.h"

namespace libnoisemaker {

Value compile_state_dsl(const JsString& dsl, EffectRegistry& registry);
// The version that a program's `shaders` directive names, or null. Raises the
// parser's error for a directive, or a program with one, that does not parse.
Value extract_shaders_pragma(const Value& dsl);
Value extract_effects_from_dsl(const JsString& dsl, EffectRegistry& registry);

}  // namespace libnoisemaker
