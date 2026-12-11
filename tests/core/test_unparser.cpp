#include "check.h"
#include "core/edit/unparser.h"
#include "core/value/json.h"

#include <string>

int main() {
    using libnoisemaker::JsError;
    using libnoisemaker::JsString;
    using libnoisemaker::Value;

    const auto expect_text = [](const char* source, const JsString& expected) {
        const Value result = libnoisemaker::format_let_expr(libnoisemaker::json::parse(source));
        NM_CHECK(result.is_string());
        NM_CHECK(result.as_string() == expected);
    };
    const auto expect_type_error = [](const char* source, const JsString& expected) {
        try {
            (void)libnoisemaker::format_let_expr(libnoisemaker::json::parse(source));
            NM_CHECK(false);
        } catch (const JsError& error) {
            NM_CHECK(error.name() == u"TypeError");
            NM_CHECK(error.message() == expected);
        }
    };
    const auto expect_range_error = [](const char* source, const JsString& expected) {
        try {
            (void)libnoisemaker::format_let_expr(libnoisemaker::json::parse(source));
            NM_CHECK(false);
        } catch (const JsError& error) {
            NM_CHECK(error.name() == u"RangeError");
            NM_CHECK(error.message() == expected);
        }
    };

    expect_text(R"({"type":"Number","value":null})", u"null");
    expect_text(R"({"type":"Number","value":"3"})", u"3");
    expect_text(R"({"type":"Number"})", u".und");
    expect_text(R"({"type":"Number","value":"3e2"})", u"300");
    expect_text(R"({"type":"Number","value":"1e2e3"})", u"100");
    expect_text(R"({"type":"Number","value":"ee"})", u"0.");
    expect_text(R"({"type":"Number","value":"1A.2E2"})", u"1a20");
    expect_text(R"({"type":"Number","value":"ABCDE1"})", u"abcd0");
    expect_text(R"({"type":"Number","value":"\u00c4"})", u"\u00c4");
    expect_text(R"({"type":"Number","value":"\u00c4e1"})", u"\u00e40");
    expect_text(R"({"type":"Number","value":"\u0130e1"})", u"i\u03070");
    expect_text(R"({"type":"Number","value":"\u0130e-1"})", u"i.\u0307");
    expect_text(R"({"type":"Number","value":"\u03a3e1"})", u"\u03c30");
    expect_text(R"({"type":"Number","value":"\u0391\u03a3 e1"})", u"\u03b1\u03c2 0");
    expect_text(R"({"type":"Number","value":"\u0391\u03a3.e1"})", u"\u03b1\u03c30");
    expect_text(R"({"type":"Number","value":"\ud801\udc00e1"})", JsString{char16_t(0xD801), char16_t(0xDC28), u'0'});
    expect_text(R"({"type":"Number","value":"\ud801\udc00e-1"})", JsString{char16_t(0xD801), u'.', char16_t(0xDC28)});
    {
        libnoisemaker::Object node;
        node.set(u"type", Value(u"Number"));
        node.set(u"value", Value(JsString{char16_t(0xD800), u'e', u'1'}));
        const Value res = libnoisemaker::format_let_expr(Value(std::move(node)));
        NM_CHECK(res.is_string() && res.as_string() == JsString({char16_t(0xD800), u'0'}));
    }
    expect_text(R"({"type":"Number","value":"1eInfinity"})", u".1");
    expect_text(R"({"type":"Number","value":"1.2.3e1"})", u"12");
    expect_text(R"({"type":"Number","value":"1.2.3e-1"})", u"0.12");
    expect_range_error(R"({"type":"Number","value":"1e1000000000000"})", u"Invalid string length");
    const std::string overflow = R"({"type":"Number","value":"1e)" + std::string(310, '9') + R"("})";
    expect_range_error(overflow.c_str(), u"Invalid count value: Infinity");
    expect_type_error(R"({"type":"ArrayLiteral","elements":[{"type":"Member","path":"a.b"}]})",
                      u"(node.path ?? []).join is not a function");
    expect_text(R"({"type":"ArrayLiteral","elements":[{"type":"Member","path":null}]})", u"[]");
    expect_type_error(R"({"type":"ArrayLiteral","elements":[{"type":"Color","value":null}]})",
                      u"components is not iterable");
    expect_text(R"({"type":"ArrayLiteral","elements":[{"type":"Color","value":"red"}]})",
                u"[#NaNNaNNaN]");
    expect_text(R"({"type":"ArrayLiteral","elements":[{"type":"Color","value":"rgba"}]})",
                u"[#NaNNaNNaNNaN]");
    expect_text(R"({"type":"ArrayLiteral","elements":[{"type":"Color","value":[1,0,0,"x"]}]})",
                u"[#ff0000NaN]");
    expect_text(R"({"type":"Number","value":3.141592653589793})", u"3.141592653589793");
    expect_text(R"({"type":"Number","value":0.1234567890123})", u"0.1234567890123");
    expect_text(R"({"type":"ArrayLiteral","elements":[{"type":"Number","value":3.141592653589793},)"
                R"({"type":"Number","value":0.1234567890123}]})",
                u"[3.141592653589793, 0.1234567890123]");
    expect_text(R"({"type":"Number","value":-0})", u"-0");
    expect_text(R"({"type":"ArrayLiteral","elements":[{"type":"Number","value":-0}]})", u"[-0]");
    return 0;
}
