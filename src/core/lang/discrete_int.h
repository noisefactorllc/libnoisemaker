#pragma once

#include "core/value/value.h"

// discrete_int.h -- exact integers for `type: "int"` parameters. Port of the
// REFERENCE shaders/src/lang/discrete-int.js.

namespace libnoisemaker {

// A 32-bit float holds each integer below this magnitude exactly.
inline constexpr double kDiscreteIntLimit = 16777216.0;

// Whether a value is an integer strictly inside that range.
bool isValidDiscreteIntBound(const Value& value);

struct DiscreteIntResult {
    bool ok = false;
    bool nonFinite = false;  // Why a value is not ok: not finite, or out of range.
    double rounded = 0.0;
    double value = 0.0;
    bool outOfRange = false;
};

// Round a number, with ties toward +Infinity, and clamp it to the bounds that
// are valid. Frame expressions check transport precision after clamping.
DiscreteIntResult coerceDiscreteInt(double raw, const Value& min = Value(), const Value& max = Value(),
                                    bool validateClampedResult = false);

inline constexpr char16_t kIntegerCallSeed[] = u"integerCallSeed";
bool isRuntimeIntegerFunction(const Value& value, const Value& spec, const Value& graph);

} // namespace libnoisemaker
