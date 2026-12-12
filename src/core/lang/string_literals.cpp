#include "string_literals.h"

#include "core/edit/jsv.h"

#include <cstddef>
#include <optional>
#include <string_view>

namespace libnoisemaker {

namespace {

std::optional<char16_t> hexUnit(const JsString& digits) {
    if (digits.size() != 4) return std::nullopt;
    unsigned unit = 0;
    for (const char16_t c : digits) {
        unsigned digit = 0;
        if (c >= u'0' && c <= u'9') digit = c - u'0';
        else if (c >= u'a' && c <= u'f') digit = c - u'a' + 10;
        else if (c >= u'A' && c <= u'F') digit = c - u'A' + 10;
        else return std::nullopt;
        unit = unit * 16 + digit;
    }
    return static_cast<char16_t>(unit);
}

} // namespace

JsString decodeJsonStringLiteralContent(const JsString& raw) {
    const Value parsed = jsv::json_parse_string_body(raw);
    if (parsed.is_string()) return parsed.as_string();

    // A raw double quote means the source used single quotes. Decode the small
    // escape set the lexer accepts there, and keep unknown escapes.
    constexpr std::u16string_view escapes = u"'\"/\\nrtbfv0";
    constexpr std::u16string_view decodedEscapes{u"'\"/\\\n\r\t\b\f\v\0", escapes.size()};
    JsString decoded;
    for (std::size_t i = 0; i < raw.size(); ++i) {
        if (raw[i] != u'\\' || i + 1 >= raw.size()) {
            decoded += raw[i];
            continue;
        }
        const char16_t next = raw[++i];
        if (next == u'u') {
            if (const auto unit = hexUnit(raw.substr(i + 1, 4))) {
                decoded += *unit;
                i += 4;
            } else {
                decoded += u"\\u";
            }
        } else if (const std::size_t known = escapes.find(next); known != std::u16string_view::npos) {
            decoded += decodedEscapes[known];
        } else {
            decoded += u'\\';
            decoded += next;
        }
    }
    return decoded;
}

} // namespace libnoisemaker
