#include "check.h"
#include "core/edit/error_formatter.h"

int main() {
    libnoisemaker::Object error;
    error.set(u"$js", u"error");
    error.set(u"name", u"SyntaxError");
    error.set(u"message", u"Unexpected token DOT at line 3 col 3");
    const libnoisemaker::JsString source = u"search synth\nnoise(\n  .write(o0)\nrender(o0)";
    NM_CHECK(libnoisemaker::is_dsl_syntax_error(libnoisemaker::Value(error)));
    NM_CHECK(libnoisemaker::format_compile_error(source, libnoisemaker::Value(error)) ==
             u"SyntaxError: Unexpected token DOT\n  --> line 3, column 3\n\n"
             u"  1 | search synth\n  2 | noise(\n  3 |   .write(o0)\n"
             u"      ^-- error here\n  4 | render(o0)");
    error.set(u"name", u"TypeError");
    NM_CHECK(!libnoisemaker::is_dsl_syntax_error(libnoisemaker::Value(error)));
    NM_CHECK(libnoisemaker::format_compile_error(source, libnoisemaker::Value(error)) ==
             u"Unexpected token DOT at line 3 col 3");

    // contextLines coerces strings via JS ToNumber (binary, octal, Unicode whitespace, no C99 inf/hexfloat)
    {
        const libnoisemaker::JsString tenLines =
            u"line1\nline2\nline3\nline4\nline5\nline6\nline7\nline8\nline9\nline10";
        libnoisemaker::Object err;
        err.set(u"$js", u"error");
        err.set(u"name", u"SyntaxError");
        err.set(u"message", u"Bad token at line 5 col 3");
        auto fmtWith = [&](const libnoisemaker::JsString& ctx) {
            libnoisemaker::Object opts;
            opts.set(u"contextLines", ctx);
            return libnoisemaker::format_dsl_error(libnoisemaker::Value(tenLines),
                                                   libnoisemaker::Value(err),
                                                   libnoisemaker::Value(opts));
        };

        const auto binOut = fmtWith(u"0b10");
        NM_CHECK(binOut.find(u"3 | line3") != libnoisemaker::JsString::npos);
        NM_CHECK(binOut.find(u"2 | line2") == libnoisemaker::JsString::npos);

        const auto octOut = fmtWith(u"0o10");
        NM_CHECK(octOut.find(u"1 | line1") != libnoisemaker::JsString::npos);

        const auto infOut = fmtWith(u"inf");
        NM_CHECK(infOut.find(u"4 | line4") == libnoisemaker::JsString::npos);
        NM_CHECK(infOut.find(u"5 | line5") != libnoisemaker::JsString::npos);

        const auto hexFloatOut = fmtWith(u"0x1p2");
        NM_CHECK(hexFloatOut.find(u"4 | line4") == libnoisemaker::JsString::npos);
        NM_CHECK(hexFloatOut.find(u"5 | line5") != libnoisemaker::JsString::npos);

        const auto nbspOut = fmtWith(u"\u00a02\u00a0");
        NM_CHECK(nbspOut.find(u"3 | line3") != libnoisemaker::JsString::npos);
        NM_CHECK(nbspOut.find(u"2 | line2") == libnoisemaker::JsString::npos);

        const auto trailNbspOut = fmtWith(u"2\u00a0");
        NM_CHECK(trailNbspOut.find(u" 3 | line3") != libnoisemaker::JsString::npos);
        NM_CHECK(trailNbspOut.find(u"10 | line10") != libnoisemaker::JsString::npos);
    }
    return 0;
}
