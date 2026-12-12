#include "check.h"
#include "core/edit/error_formatter.h"

#include <limits>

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
             u"        ^-- error here\n  4 | render(o0)");
    error.set(u"name", u"TypeError");
    NM_CHECK(!libnoisemaker::is_dsl_syntax_error(libnoisemaker::Value(error)));
    NM_CHECK(libnoisemaker::format_compile_error(source, libnoisemaker::Value(error)) ==
             u"Unexpected token DOT at line 3 col 3");

    // contextLines: a finite number, floored and at least 0. Anything else is 2.
    {
        const libnoisemaker::JsString tenLines =
            u"line1\nline2\nline3\nline4\nline5\nline6\nline7\nline8\nline9\nline10";
        libnoisemaker::Object err;
        err.set(u"$js", u"error");
        err.set(u"name", u"SyntaxError");
        auto format = [&](const libnoisemaker::JsString& message, const libnoisemaker::Value& context) {
            err.set(u"message", message);
            libnoisemaker::Object opts;
            opts.set(u"contextLines", context);
            return libnoisemaker::format_dsl_error(libnoisemaker::Value(tenLines), libnoisemaker::Value(err),
                                                   libnoisemaker::Value(opts));
        };
        const libnoisemaker::JsString message = u"Bad token at line 5 col 3";
        const libnoisemaker::JsString header = u"SyntaxError: Bad token\n  --> line 5, column 3\n\n";
        const libnoisemaker::JsString marked = u"  5 | line5\n        ^-- error here";
        const auto twoLines = header + u"  3 | line3\n  4 | line4\n" + marked + u"\n  6 | line6\n  7 | line7";
        for (const libnoisemaker::Value& context : {libnoisemaker::Value(u"0b10"), libnoisemaker::Value::null(),
                 libnoisemaker::Value(std::numeric_limits<double>::infinity()), libnoisemaker::Value()}) {
            NM_CHECK(format(message, context) == twoLines);
        }
        NM_CHECK(format(message, 0) == header + marked);
        NM_CHECK(format(message, -1) == header + marked);
        NM_CHECK(format(message, 1.9) == header + u"  4 | line4\n" + marked + u"\n  6 | line6");

        // A line past the end marks the end of the program. A line before the
        // start shows no source.
        NM_CHECK(format(u"Bad at line 12 col 1", {}) ==
                 u"SyntaxError: Bad\n  --> line 12, column 1\n\n   9 | line9\n  10 | line10\n"
                 u"       ^-- end of program");
        NM_CHECK(format(u"Bad at line 0 col 0", {}) == u"SyntaxError: Bad\n  --> line 0, column 0");
    }
    return 0;
}
