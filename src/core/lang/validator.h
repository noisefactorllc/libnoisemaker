#pragma once

#include "enums.h"

// Semantic analysis of the parsed program, including the seed and part scopes.

#include <cstddef>
#include <optional>
#include <stdexcept>

namespace libnoisemaker {

class EffectRegistry;

// A function body beyond the syntax checker's nesting limit.
class UnsupportedDsl : public std::runtime_error {
public:
    explicit UnsupportedDsl(const JsText& message) : std::runtime_error(message.toStdString()) {}
};

// Resolve arguments and collect diagnostics in the plans consumed by the expander.
Value validate(const Value& ast, const EffectRegistry& registry);
JsObject validate(const JsObject& ast, const EffectRegistry& registry);

// The number validate() gives a parser node, which the copies of the node in
// the compiled result share.
std::optional<std::size_t> nodeIdentity(const Value& node);

} // namespace libnoisemaker
