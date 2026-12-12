#pragma once

#include "core/value/js_string.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <vector>

// draws.h -- seeded draws for the language's random constructs. Port of the
// REFERENCE shaders/src/lang/draws.js.
//
// A draw is a function of a seed and a key. The key is a string that names
// where the draw is written in the program, so adding, removing or skipping
// one draw never changes another. Every hash and draw is computed in 32-bit
// unsigned integers, and the mappings below fix every remaining float
// operation. The reference's tests/fixtures/seeded-draws.json holds the
// expected results.

namespace libnoisemaker::draws {

// The constant key of a call that carries its own `seed:`.
extern const JsString kPinKey;

// The mixer, a bijection on uint32, and its inverse.
std::uint32_t mix32(std::uint32_t x);
std::uint32_t unmix32(std::uint32_t h);

// FNV-1a, 32 bits, over the UTF-8 bytes of a string.
std::uint32_t fnv1a32(const JsString& text);

// The draw for a seed and a key. A seed that is not a uint32 raises a
// RangeError.
std::uint32_t drawU32(double seed, const JsString& key);

// The seed that makes a call keyed by kPinKey draw `u` again.
std::uint32_t pinSeed(std::uint32_t u);

// randInt(min, max): an integer from min to max, inclusive. Swapped bounds are
// put in order.
double randIntFrom(std::uint32_t u, double min, double max);

// rand(min, max): the top 24 bits of the draw as a fraction, then three
// separate f64 operations. Reversed bounds are not swapped.
double randFrom(std::uint32_t u, double min = 0, double max = 1);

// pick: the index of the chosen item.
std::size_t pickIndex(std::uint32_t u, std::size_t length);

// chance(p) and maybe(p): the threshold floor(p * 2^32) can be 2^32, so it is
// compared as a number.
bool chanceFrom(std::uint32_t u, double p, const JsString& what = u"chance(p)");

// The draw of one randColor component, derived from the call's one draw.
std::uint32_t colorComponentDraw(std::uint32_t u, const JsString& name);

// randColor(h:, s:, v:): a hex color. A component left out is drawn; h wraps,
// s and v must be from 0 to 1.
JsString randColorFrom(std::uint32_t u, std::optional<double> h = {}, std::optional<double> s = {},
                       std::optional<double> v = {});

// Path segments that locate a call inside a value expression: an argument of a
// call with a known signature, an argument of pick, a component of a vector or
// an array, and an operand.
JsString namedSegment(const JsString& name);
JsString argSegment(std::size_t index);
JsString componentSegment(std::size_t index);
JsString operandSegment(std::size_t index);

// Join key segments with '/', leaving out empty ones.
JsString joinKey(const std::vector<JsString>& segments);

} // namespace libnoisemaker::draws
