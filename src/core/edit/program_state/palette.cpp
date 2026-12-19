#include "core/edit/program_state/palette.h"

#include "core/edit/jsv.h"

#include <array>
#include <cmath>

namespace libnoisemaker {
namespace {

struct PalettePreset {
    std::array<double, 3> amp;
    std::array<double, 3> freq;
    std::array<double, 3> offset;
    std::array<double, 3> phase;
    unsigned mode;
};

// The 55 classic Noisedeck presets from the pinned rust-gpu palette port.
constexpr std::array<PalettePreset, 55> palettes = {{
    PalettePreset{{0.76, 0.88, 0.37}, {1.0, 1.0, 1.0}, {0.93, 0.97, 0.52}, {0.21, 0.41, 0.56}, 3},
    PalettePreset{{0.56851584, 0.7740668, 0.23485267}, {1.0, 1.0, 1.0}, {0.5, 0.5, 0.5}, {0.727029, 0.08039695, 0.10427457}, 3},
    PalettePreset{{0.5, 0.5, 0.5}, {1.0, 1.0, 1.0}, {0.5, 0.5, 0.5}, {0.3, 0.2, 0.2}, 3},
    PalettePreset{{0.45, 0.2, 0.1}, {1.0, 1.0, 1.0}, {0.7, 0.2, 0.2}, {0.5, 0.4, 0.0}, 3},
    PalettePreset{{0.09, 0.59, 0.48}, {1.0, 1.0, 1.0}, {0.2, 0.31, 0.98}, {0.88, 0.4, 0.33}, 3},
    PalettePreset{{0.5, 0.5, 0.5}, {1.0, 1.0, 1.0}, {0.1, 0.4, 0.7}, {0.1, 0.1, 0.1}, 3},
    PalettePreset{{0.5, 0.5, 0.5}, {1.0, 1.0, 1.0}, {0.5, 0.5, 0.5}, {0.0, 0.1, 0.2}, 3},
    PalettePreset{{0.7259015, 0.7004237, 0.9494409}, {1.0, 1.0, 1.0}, {0.63290054, 0.37883538, 0.29405284}, {0.0, 0.1, 0.2}, 3},
    PalettePreset{{0.94, 0.33, 0.27}, {1.0, 1.0, 1.0}, {0.74, 0.37, 0.73}, {0.44, 0.17, 0.88}, 3},
    PalettePreset{{1.0, 0.7, 1.0}, {1.0, 1.0, 1.0}, {1.0, 0.4, 0.9}, {0.4, 0.5, 0.6}, 3},
    PalettePreset{{0.51, 0.39, 0.41}, {1.0, 1.0, 1.0}, {0.59, 0.53, 0.94}, {0.15, 0.41, 0.46}, 3},
    PalettePreset{{0.0, 0.0, 0.51}, {1.0, 1.0, 1.0}, {0.0, 0.0, 0.43}, {0.0, 0.0, 0.36}, 1},
    PalettePreset{{0.83, 0.45, 0.19}, {1.0, 1.0, 1.0}, {0.79, 0.45, 0.35}, {0.28, 0.91, 0.61}, 3},
    PalettePreset{{0.5, 0.5, 0.5}, {1.0, 1.0, 1.0}, {0.5, 0.5, 0.5}, {0.0, 0.2, 0.25}, 3},
    PalettePreset{{0.5, 0.5, 0.5}, {1.0, 1.0, 1.0}, {0.22, 0.48, 0.62}, {0.1, 0.3, 0.2}, 3},
    PalettePreset{{0.02, 0.92, 0.76}, {1.0, 1.0, 1.0}, {0.51, 0.49, 0.51}, {0.71, 0.23, 0.66}, 1},
    PalettePreset{{0.5, 0.5, 0.5}, {2.0, 2.0, 2.0}, {0.5, 0.5, 0.5}, {1.0, 1.0, 1.0}, 3},
    PalettePreset{{0.79, 0.56, 0.22}, {1.0, 1.0, 1.0}, {0.96, 0.5, 0.49}, {0.15, 0.98, 0.87}, 3},
    PalettePreset{{0.75804377, 0.62868536, 0.2227562}, {1.0, 1.0, 1.0}, {0.35536355, 0.12935615, 0.17060602}, {0.0, 0.25, 0.5}, 3},
    PalettePreset{{0.79, 0.5, 0.23}, {1.0, 1.0, 1.0}, {0.75, 0.47, 0.45}, {0.08, 0.84, 0.16}, 3},
    PalettePreset{{0.7, 0.81, 0.73}, {1.0, 1.0, 1.0}, {0.1, 0.22, 0.27}, {0.99, 0.12, 0.94}, 3},
    PalettePreset{{0.5, 0.5, 0.5}, {0.0, 0.0, 1.0}, {0.5, 0.5, 0.5}, {0.5, 0.5, 0.5}, 3},
    PalettePreset{{0.5, 0.5, 0.5}, {0.0, 1.0, 1.0}, {0.5, 0.5, 0.5}, {0.5, 0.5, 0.5}, 3},
    PalettePreset{{0.5, 0.5, 0.5}, {0.0, 1.0, 0.0}, {0.5, 0.5, 0.5}, {0.5, 0.5, 0.5}, 3},
    PalettePreset{{0.5, 0.5, 0.5}, {1.0, 0.0, 1.0}, {0.5, 0.5, 0.5}, {0.5, 0.5, 0.5}, 3},
    PalettePreset{{0.5, 0.5, 0.5}, {1.0, 0.0, 0.0}, {0.5, 0.5, 0.5}, {0.5, 0.5, 0.5}, 3},
    PalettePreset{{0.5, 0.5, 0.5}, {1.0, 1.0, 0.0}, {0.5, 0.5, 0.5}, {0.5, 0.5, 0.5}, 3},
    PalettePreset{{0.74, 0.33, 0.09}, {1.0, 1.0, 1.0}, {0.62, 0.2, 0.2}, {0.2, 0.1, 0.0}, 3},
    PalettePreset{{0.56, 0.68, 0.39}, {1.0, 1.0, 1.0}, {0.72, 0.07, 0.62}, {0.25, 0.4, 0.41}, 3},
    PalettePreset{{0.78, 0.39, 0.07}, {1.0, 1.0, 1.0}, {0.0, 0.53, 0.33}, {0.94, 0.92, 0.9}, 3},
    PalettePreset{{0.5, 0.5, 0.5}, {1.0, 1.0, 1.0}, {0.2, 0.64, 0.62}, {0.15, 0.2, 0.3}, 3},
    PalettePreset{{0.5, 0.5, 0.5}, {1.0, 1.0, 1.0}, {0.64, 0.12, 0.84}, {0.1, 0.25, 0.15}, 3},
    PalettePreset{{0.42, 0.42, 0.04}, {1.0, 1.0, 1.0}, {0.47, 0.27, 0.27}, {0.41, 0.14, 0.11}, 3},
    PalettePreset{{0.65, 0.4, 0.11}, {1.0, 1.0, 1.0}, {0.72, 0.45, 0.08}, {0.71, 0.8, 0.84}, 3},
    PalettePreset{{0.62, 0.79, 0.11}, {1.0, 1.0, 1.0}, {0.22, 0.56, 0.17}, {0.15, 0.1, 0.25}, 3},
    PalettePreset{{0.5, 0.5, 0.5}, {1.0, 1.0, 1.0}, {0.41, 0.22, 0.67}, {0.2, 0.25, 0.2}, 3},
    PalettePreset{{0.5, 0.5, 0.5}, {1.0, 1.0, 1.0}, {0.5, 0.5, 0.5}, {0.25, 0.5, 0.75}, 3},
    PalettePreset{{0.6059281, 0.17591387, 0.17166573}, {1.0, 1.0, 1.0}, {0.5224456, 0.3864609, 0.36020845}, {0.0, 0.25, 0.5}, 3},
    PalettePreset{{0.6059281, 0.17591387, 0.17166573}, {2.0, 2.0, 2.0}, {0.5224456, 0.3864609, 0.36020845}, {0.0, 0.25, 0.5}, 3},
    PalettePreset{{0.42, 0.0, 0.0}, {2.0, 2.0, 2.0}, {0.45, 0.5, 0.42}, {0.63, 1.0, 1.0}, 2},
    PalettePreset{{0.5, 0.5, 0.5}, {1.0, 1.0, 1.0}, {0.83, 0.6, 0.63}, {0.3, 0.1, 0.0}, 3},
    PalettePreset{{0.5, 0.5, 0.5}, {1.0, 1.0, 1.0}, {0.6, 0.4, 0.1}, {0.3, 0.2, 0.1}, 3},
    PalettePreset{{0.46, 0.73, 0.19}, {1.0, 1.0, 1.0}, {0.27, 0.79, 0.78}, {0.27, 0.16, 0.04}, 2},
    PalettePreset{{0.67, 0.25, 0.27}, {1.0, 1.0, 1.0}, {0.74, 0.48, 0.46}, {0.07, 0.79, 0.39}, 3},
    PalettePreset{{0.9, 0.43, 0.34}, {1.0, 1.0, 1.0}, {0.56, 0.69, 0.32}, {0.03, 0.8, 0.4}, 3},
    PalettePreset{{0.73, 0.36, 0.52}, {1.0, 1.0, 1.0}, {0.78, 0.68, 0.15}, {0.74, 0.93, 0.28}, 3},
    PalettePreset{{1.0, 0.0, 0.8}, {1.0, 1.0, 1.0}, {0.0, 0.0, 0.0}, {0.0, 0.5, 0.1}, 3},
    PalettePreset{{1.0, 0.25, 0.5}, {0.5, 0.5, 0.5}, {0.0, 0.0, 0.25}, {0.5, 0.0, 0.0}, 3},
    PalettePreset{{0.5, 0.5, 0.5}, {1.0, 1.0, 1.0}, {0.26, 0.57, 0.03}, {0.0, 0.1, 0.3}, 3},
    PalettePreset{{0.28, 0.08, 0.65}, {1.0, 1.0, 1.0}, {0.48, 0.6, 0.03}, {0.1, 0.15, 0.3}, 2},
    PalettePreset{{0.65, 0.93, 0.73}, {1.0, 1.0, 1.0}, {0.31, 0.21, 0.27}, {0.43, 0.45, 0.48}, 3},
    PalettePreset{{0.9, 0.76, 0.63}, {1.0, 1.0, 1.0}, {0.0, 0.19, 0.68}, {0.43, 0.23, 0.32}, 3},
    PalettePreset{{0.78, 0.63, 0.68}, {1.0, 1.0, 1.0}, {0.41, 0.03, 0.16}, {0.81, 0.61, 0.06}, 3},
    PalettePreset{{0.97, 0.74, 0.23}, {1.0, 1.0, 1.0}, {0.97, 0.38, 0.35}, {0.34, 0.41, 0.44}, 3},
    PalettePreset{{0.68, 0.79, 0.57}, {1.0, 1.0, 1.0}, {0.56, 0.35, 0.14}, {0.73, 0.9, 0.99}, 3},
}};

Value vec3(const std::array<double, 3>& components) {
    return Value(Array{Value(components[0]), Value(components[1]), Value(components[2])});
}

}  // namespace

Value expand_palette_value(const Value& index) {
    // Number.isInteger: only a number can expand, so arrays, booleans and
    // strings take the null result even when Number() would coerce them.
    if (!index.is_number()) return Value::null();
    const double number = jsv::to_number(index);
    if (!std::isfinite(number) || std::trunc(number) != number) return Value::null();
    if (number <= 0.0 || number > static_cast<double>(palettes.size())) return Value::null();
    const double position = number - 1.0;
    const auto& preset = palettes[static_cast<std::size_t>(position)];
    Object out;
    out.set(u"paletteOffset", vec3(preset.offset));
    out.set(u"paletteAmp", vec3(preset.amp));
    out.set(u"paletteFreq", vec3(preset.freq));
    out.set(u"palettePhase", vec3(preset.phase));
    out.set(u"paletteMode", Value(static_cast<double>(preset.mode)));
    return Value(std::move(out));
}

}  // namespace libnoisemaker
