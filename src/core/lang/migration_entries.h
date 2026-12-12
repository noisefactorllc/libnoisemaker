#pragma once

#include "core/js/text.h"

// migration_entries.h -- the names that an element is counted and drawn under.
// Port of the REFERENCE shaders/src/lang/migration-entries.js, without the
// entries that name a rewrite rule: no draw depends on those.

namespace libnoisemaker {

// The first name of an op through the rename and merge entries. Where two
// entries lead to one name, as two effects merged into one, the name is its
// own first name.
js::JsText drawKeyEffectName(const js::JsText& op);

// The first name of an input through the rename entries of its op's chain: the
// name its draws are keyed by.
js::JsText drawKeyParamName(const js::JsText& op, const js::JsText& param);

// The original input name on `originOp` for an input moved onto split target
// `op`.
js::JsText drawKeySplitParamName(const js::JsText& originOp, const js::JsText& op, const js::JsText& param);

// Whether `originOp` reaches `op` through rename and merge entries.
bool isMergeOrRenameOrigin(const js::JsText& originOp, const js::JsText& op);

// Whether `op` is a recorded split-step target generated from `originOp`.
bool isValidSplitOrigin(const js::JsText& originOp, const js::JsText& op);

// Whether `originOp` is a recorded migration predecessor of `op`.
bool isValidDrawOrigin(const js::JsText& originOp, const js::JsText& op);

} // namespace libnoisemaker
