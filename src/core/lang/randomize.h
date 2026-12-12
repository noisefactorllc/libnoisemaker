#pragma once

#include "core/lang/enums.h"

#include <functional>

// randomize.h -- resolution of the language's random constructs. Port of the
// REFERENCE shaders/src/lang/randomize.js.
//
// The validator calls resolveRandom on a value that contains a random call. It
// returns the value with every random call, and the arithmetic around them,
// replaced by a literal node. Each call draws from the seed of its scope and
// from a key: the key of the place the value is written, extended by the
// call's path inside the value. The source keeps the calls; only the compiled
// program holds the results.

namespace libnoisemaker {

// An error in a random call, reported with the node it concerns.
struct RandomCallError {
    JsValue node;
    JsText message;
    JsText code = u"S012";
    // The arithmetic gave no finite number.
    bool nonFinite = false;
};

struct RandomContext {
    // The scope's seed, and the key of the place the value is written.
    double seed = 0;
    JsText key;
    // Whether a `let` hides a random function's name.
    std::function<bool(const JsText&)> isShadowed;
    // The choices of an effect's parameter.
    std::function<JsList(const JsValue& effect, const JsValue& param)> choicesFor;
};

// The hidden member that holds a random call's draw, so that a pin can write
// the seed that reproduces it.
inline const JsText kDraw(u"_draw");

// vec2, vec3 or vec4.
bool isVectorName(const JsText& name);

// Whether a value contains a random call. An effect passed as a value is
// compiled as its own element, so the walk stops there.
bool containsRandom(const JsValue& node);

// Whether a source text calls a random function, for arrow function bodies,
// which are evaluated at run time and must not draw.
bool sourceCallsRandom(const JsText& src);

// Resolve every random call in a value, and record each call's draw on it.
JsValue resolveRandom(JsValue& node, const RandomContext& ctx, const std::vector<JsString>& path = {});

} // namespace libnoisemaker
