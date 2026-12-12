#include "discrete_int.h"
#include "shaders_pragma.h"

#include "core/value/js_math.h"

#include <cmath>

namespace libnoisemaker {

bool isValidDiscreteIntBound(const Value& value) {
    return value.is_number() && std::isfinite(value.as_number()) && std::trunc(value.as_number()) == value.as_number()
        && std::fabs(value.as_number()) < kDiscreteIntLimit;
}

bool isRuntimeIntegerFunction(const Value& value, const Value& spec, const Value& graph) {
    if (!value.is_object() || !spec.is_object()) return false;
    const auto* fn = value.as_object().find(u"fn");
    const auto* type = spec.as_object().find(u"type");
    if (!fn || !fn->is_function() || !type || !type->is_string() || type->as_string() != u"int") return false;
    const auto* version = graph.is_object() ? graph.as_object().find(u"shaders") : nullptr;
    return !version || !version->is_string() || !isLegacy1xShadersVersion(version->as_string());
}

DiscreteIntResult coerceDiscreteInt(double raw, const Value& min, const Value& max, bool validateClampedResult) {
    DiscreteIntResult result;
    result.nonFinite = !std::isfinite(raw);
    if (result.nonFinite) return result;
    // Adding +0 turns -0 into +0.
    const double rounded = js::round(raw) + 0.0;
    if (!validateClampedResult && (std::fabs(raw) >= kDiscreteIntLimit || std::fabs(rounded) >= kDiscreteIntLimit))
        return result;
    double clamped = rounded;
    if (isValidDiscreteIntBound(min) && clamped < min.as_number()) clamped = min.as_number();
    if (isValidDiscreteIntBound(max) && clamped > max.as_number()) clamped = max.as_number();
    if (std::fabs(clamped) >= kDiscreteIntLimit) return result;
    result.ok = true;
    result.rounded = rounded;
    result.value = clamped + 0.0;
    result.outOfRange = clamped != rounded;
    return result;
}

} // namespace libnoisemaker
