#pragma once

#include "core/value/value.h"

// arg_values.h -- a text for a compiled argument value. Port of the REFERENCE
// shaders/src/lang/argValues.js.

namespace libnoisemaker {

// The value as JSON with these changes: numbers keep NaN, the infinities and
// -0, and object keys are sorted, so the same value rebuilt in another key
// order gives the same text. Undefined reads as null, and undefined and
// function members are left out.
JsString argValueKey(const Value& value);

} // namespace libnoisemaker
