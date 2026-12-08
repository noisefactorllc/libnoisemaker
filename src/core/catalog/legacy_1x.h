#pragma once

#include "core/lang/effect_registry.h"

#include <map>
#include <optional>
#include <string>

namespace libnoisemaker {

struct Legacy1xEdition {
    JsText edition;
    JsText tag;
    JsText revision;
    JsText contentDigest;
    EffectRegistry registry;
    // Keyed by "ns/name" (and "ns/func" if different) -> (progName -> sha256 blob hash)
    std::map<JsText, std::map<JsText, JsText>> shaderIndex;
};

// Resolve requested shaders pragma ("1", "1.0", "1.5", "1.5.48", "1.0.359", "1.0.353")
// to canonical immutable edition string; throws CompilationError("ERR_UNSUPPORTED_SHADERS_EDITION")
// if invalid or not bundled.
JsText resolveLegacy1xEdition(const JsText& requested);

// Load (lazily cached, read-only) the immutable legacy 1.x edition for `requested`.
// Throws CompilationError("ERR_UNSUPPORTED_SHADERS_EDITION") if unbundled or corrupt.
const Legacy1xEdition& getLegacy1xEdition(const JsText& requested);

// Build a fresh per-compile EffectRegistry from the immutable legacy 1.x edition,
// overlaying only caller-registered user.* effects/ops/starters/enums from `callerRegistry`
// without mutating either the cached edition or `callerRegistry`.
EffectRegistry buildLegacy1xRegistryWithUserOverlay(const Legacy1xEdition& edition,
                                                    const EffectRegistry& callerRegistry);

// Look up a built-in WGSL shader exclusively inside the immutable legacy 1.x store.
// Never falls back to the rolling 2.x catalog.
std::optional<JsText> lookupLegacy1xShader(const Legacy1xEdition& edition,
                                           const JsText& effectId,
                                           const JsText& progName);

}  // namespace libnoisemaker
