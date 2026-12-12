#pragma once

#include "core/value/value.h"

// string_literals.h -- the content of a DSL string literal. Port of the
// REFERENCE shaders/src/lang/stringLiterals.js.

namespace libnoisemaker {

// Decode the raw content of a JSON-escaped DSL string. The lexer keeps escapes
// as written, so the fields that hold an input's identity decode them here. An
// escape that JSON does not have keeps its text.
JsString decodeJsonStringLiteralContent(const JsString& raw);

} // namespace libnoisemaker
