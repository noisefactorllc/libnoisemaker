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
    expect_text(R"({"type":"Number","value":"1eInfinity"})", u".1");
    expect_text(R"({"type":"Number","value":"1.2.3e1"})", u"12");
    expect_text(R"({"type":"Number","value":"1.2.3e-1"})", u"0.12");
    expect_range_error(R"({"type":"Number","value":"1e1000000000000"})", u"Invalid string length");
    const std::string overflow = R"({"type":"Number","value":"1e)" + std::string(310, '9') + R"("})";
    expect_range_error(overflow.c_str(), u"Invalid count value: Infinity");
    expect_type_error(R"({"type":"ArrayLiteral","elements":[{"type":"Member","path":"a.b"}]})",
                      u"expr.path.join is not a function");
    expect_type_error(R"({"type":"ArrayLiteral","elements":[{"type":"Member","path":null}]})",
                      u"Cannot read properties of null (reading 'join')");
    expect_text(R"({"type":"ArrayLiteral","elements":[{"type":"Color","value":null}]})",
                u"[[object Object]]");
    expect_text(R"({"type":"ArrayLiteral","elements":[{"type":"Color","value":"red"}]})",
                u"[[object Object]]");
    expect_text(R"({"type":"ArrayLiteral","elements":[{"type":"Color","value":"rgba"}]})",
                u"[[object Object]]");
    expect_text(R"({"type":"ArrayLiteral","elements":[{"type":"Color","value":[1,0,0,"x"]}]})",
                u"[#ff0000]");
    return 0;
}
