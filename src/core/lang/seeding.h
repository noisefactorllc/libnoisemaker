#pragma once

#include "core/value/value.h"

#include <cstddef>
#include <functional>
#include <optional>
#include <string>
#include <utility>
#include <vector>

// seeding.h -- seed edits on a compiled program: the program seed, the binding
// of a parameter, and pins. Port of the REFERENCE shaders/src/lang/seeding.js.
// Each edit changes the compiled program in place, and the caller unparses it
// to get the new source.
//
// The reference tells parser nodes apart by object identity. The copies of a
// node in this port's compiled program share a number (see nodeIdentity in
// validator.h), and an edit changes every copy.
//
// A step is addressed as ProgramState addresses it: by its index among the
// steps of the program's top-level chains, in order.

namespace libnoisemaker::seeding {

// The name of the part in `compiled.parts` that contains the node with this
// identity.
std::optional<JsString> owningPart(const Value& compiled, std::size_t identity);

// How many instances of a part the program holds, counted through every
// enclosing part and through `maybe` and `if` branches.
std::size_t partInstanceCount(const Value& compiled, const JsString& partName);

// Set the program seed, or remove it with null. A seed that is not a uint32
// raises a RangeError.
void setProgramSeed(Value& compiled, const Value& seed);

// How a parameter's value is set: `random`, by a random call or by the random
// let it names, or `inherited-seed`, from the program seed.
struct Binding {
    JsString kind;
    std::optional<JsString> let;
};
std::optional<Binding> bindingOf(const Value& compiled, double stepIndex, const JsString& param);

// Pin a parameter: write into every random call its value depends on the
// `seed:` that reproduces its draw, so the value stays through reseeds and
// structural edits. An inherited seed becomes the effect's own seed. Returns
// false when the parameter has nothing to pin.
bool pinParameter(Value& compiled, double stepIndex, const JsString& param);

// Unpin a parameter: remove the `seed:` from the random calls its value
// depends on, except those that a parameter in `keep` also depends on.
bool unpinParameter(Value& compiled, double stepIndex, const JsString& param,
                    const std::vector<std::pair<double, JsString>>& keep = {});

// Looks up an effect definition by its op and namespace.
using EffectLookup = std::function<Value(const Value& op, const Value& ns)>;

// The compile-time structure, part and branch decisions, define values and
// automation bindings of a compiled program, as text. Two programs whose keys
// differ need a pipeline recompile, even when their effects are the same.
std::optional<std::string> compiledRecompileKey(const Value& compiled, const EffectLookup& getEffect = {});

} // namespace libnoisemaker::seeding
