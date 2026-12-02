#pragma once

#include <string>

// js_unicode.h -- ECMAScript source character classes, as V8 applies them
// (identifier tables from ICU; see js_unicode.cpp).

namespace libnoisemaker::js {

// IdentifierStartChar: ID_Start, `$` or `_`.
bool isIdStartCodePoint(char32_t cp);
// IdentifierPartChar: ID_Continue, `$`, ZWNJ or ZWJ (`_` is in ID_Continue).
bool isIdPartCodePoint(char32_t cp);
// WhiteSpace: TAB, VT, FF, ZWNBSP and the Zs category (SP and NBSP among it).
bool isWhiteSpace(char32_t cp);
// LineTerminator: LF, CR, LS, PS.
bool isLineTerminator(char32_t cp);

// ECMAScript String.prototype.toLowerCase() over UTF-16 code units (ICU 78 / Unicode 17,
// including U+0130 expansion, supplementary planes, lone surrogate preservation, and Final_Sigma).
std::u16string toLowerCase(const std::u16string& input);

} // namespace libnoisemaker::js
