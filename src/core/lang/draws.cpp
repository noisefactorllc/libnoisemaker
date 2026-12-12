#include "core/lang/draws.h"

#include "core/edit/jsv.h"
#include "core/value/js_number.h"

#include <algorithm>
#include <cmath>
#include <string>
#include <utility>

namespace libnoisemaker::draws {
namespace {

constexpr double kTwo32 = 4294967296.0;
constexpr double kTwo24 = 16777216.0;
constexpr double kInt32Min = -2147483648.0;
constexpr double kInt32Max = 2147483647.0;

JsString number(std::size_t n) { return utf8_to_js(std::to_string(n)); }

[[noreturn]] void rangeError(JsString message) { throw JsError(u"RangeError", std::move(message)); }

std::uint32_t invertXorShift(std::uint32_t y, int shift) {
    std::uint32_t x = y;
    for (int i = 0; i < 32; i += shift) x = y ^ (x >> shift);
    return x;
}

// Newton iteration for the inverse of an odd number modulo 2^32.
constexpr std::uint32_t inverseOdd(std::uint32_t a) {
    std::uint32_t x = a;
    for (int i = 0; i < 5; ++i) x *= 2u - a * x;
    return x;
}

constexpr std::uint32_t kMulA = 0x21F0AAADu;
constexpr std::uint32_t kMulB = 0x735A2D97u;
constexpr std::uint32_t kStep = 0x9E3779B9u;

bool isInteger(double value) { return std::isfinite(value) && std::trunc(value) == value; }

void assertInt32Bound(double value, const char16_t* what) {
    if (!isInteger(value)) {
        rangeError(JsString(u"randInt(min, max) requires whole-number bounds, got ") + what + u' '
                   + js::numberToString(value));
    }
    if (value < kInt32Min || value > kInt32Max) {
        rangeError(JsString(u"randInt(min, max) bounds must be from -2147483648 to 2147483647, got ") + what + u' '
                   + js::numberToString(value));
    }
}

void appendHexByte(JsString& out, double c) {
    static constexpr char16_t kDigits[] = u"0123456789abcdef";
    const auto byte = static_cast<unsigned>(std::min(255.0, std::max(0.0, std::floor(255 * c + 0.5))));
    out.push_back(kDigits[byte >> 4]);
    out.push_back(kDigits[byte & 15]);
}

} // namespace

const JsString kPinKey = u"pin";

std::uint32_t mix32(std::uint32_t x) {
    std::uint32_t z = x + kStep;
    z = (z ^ (z >> 16)) * kMulA;
    z = (z ^ (z >> 15)) * kMulB;
    return z ^ (z >> 15);
}

std::uint32_t unmix32(std::uint32_t h) {
    std::uint32_t z = invertXorShift(h, 15);
    z *= inverseOdd(kMulB);
    z = invertXorShift(z, 15);
    z *= inverseOdd(kMulA);
    z = invertXorShift(z, 16);
    return z - kStep;
}

std::uint32_t fnv1a32(const JsString& text) {
    std::uint32_t h = 0x811C9DC5u;
    for (const char c : js_to_utf8(text)) {
        h ^= static_cast<unsigned char>(c);
        h *= 0x01000193u;
    }
    return h;
}

std::uint32_t drawU32(double seed, const JsString& key) {
    if (!isInteger(seed) || seed < 0 || seed >= kTwo32) {
        rangeError(u"seed must be an integer from 0 to 4294967295, got " + js::numberToString(seed));
    }
    return mix32(mix32(static_cast<std::uint32_t>(seed)) ^ fnv1a32(key));
}

std::uint32_t pinSeed(std::uint32_t u) { return unmix32(unmix32(u) ^ fnv1a32(kPinKey)); }

double randIntFrom(std::uint32_t u, double min, double max) {
    assertInt32Bound(min, u"min");
    assertInt32Bound(max, u"max");
    if (max < min) std::swap(min, max);
    // The range can be 2^32, which a uint32 cannot hold.
    const auto range = static_cast<std::uint64_t>(max - min + 1);
    return min + static_cast<double>(u % range);
}

double randFrom(std::uint32_t u, double min, double max) {
    if (!std::isfinite(min) || !std::isfinite(max)) rangeError(u"rand(min, max) requires numeric arguments");
    const double f = (u >> 8) / kTwo24;
    const double d = max - min;
    if (!std::isfinite(d)) {
        const double low = min * (1 - f);
        const double high = max * f;
        return low + high;
    }
    const double m = f * d;
    return min + m;
}

std::size_t pickIndex(std::uint32_t u, std::size_t length) {
    if (length < 1) rangeError(u"pick needs at least one value");
    return u % length;
}

bool chanceFrom(std::uint32_t u, double p, const JsString& what) {
    if (std::isnan(p)) rangeError(what + u" requires a numeric probability");
    if (p < 0 || p > 1) rangeError(what + u": the probability must be between 0 and 1");
    return u < std::floor(p * kTwo32);
}

std::uint32_t colorComponentDraw(std::uint32_t u, const JsString& name) { return mix32(u ^ fnv1a32(name)); }

JsString randColorFrom(std::uint32_t u, std::optional<double> h, std::optional<double> s, std::optional<double> v) {
    const double hue = h ? *h : randFrom(colorComponentDraw(u, u"h"));
    const double saturation = s ? *s : randFrom(colorComponentDraw(u, u"s"));
    const double value = v ? *v : randFrom(colorComponentDraw(u, u"v"));
    if (!std::isfinite(hue)) rangeError(u"randColor(): h must be a number");
    if (!(saturation >= 0 && saturation <= 1)) rangeError(u"randColor(): s must be between 0 and 1");
    if (!(value >= 0 && value <= 1)) rangeError(u"randColor(): v must be between 0 and 1");
    const double hw = hue - std::floor(hue);
    JsString out = u"#";
    for (const int n : {5, 3, 1}) {
        double k = n + 6 * hw;
        if (k >= 6) k -= 6;
        const double m = std::max(0.0, std::min({k, 4 - k, 1.0}));
        const double vs = value * saturation;
        const double drop = vs * m;
        appendHexByte(out, value - drop);
    }
    return out;
}

JsString namedSegment(const JsString& name) { return u"k:" + name; }
JsString argSegment(std::size_t index) { return u"a" + number(index); }
JsString componentSegment(std::size_t index) { return u"c" + number(index); }
JsString operandSegment(std::size_t index) { return u"o" + number(index); }

JsString joinKey(const std::vector<JsString>& segments) {
    JsString out;
    for (const JsString& segment : segments) {
        if (segment.empty()) continue;
        if (!out.empty()) out += u'/';
        out += segment;
    }
    return out;
}

} // namespace libnoisemaker::draws
