// Regression test: the JSON writer must write a double as the shortest
// number that reads back unchanged, and it must do so independently of the
// locale of the process.
//
// Before the fix the writer used std::snprintf(buf, "%.17g", d), which had
// two problems:
//   * std::snprintf honours the active LC_NUMERIC locale. Under a locale
//     with a comma as the decimal separator (es_ES, de_DE, fr_FR) it wrote
//     "1,5", which is not JSON at all, so every client that parsed the
//     answer rejected it.
//   * "%.17g" always wrote 17 significant digits, so 0.1 came out as
//     "0.10000000000000001" even though "0.1" says exactly the same thing.
//
// The writer now uses the shortest spelling that round trips and never
// depends on the locale of the process.
#include <clocale>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iomanip>
#include <limits>
#include <locale>
#include <sstream>
#include <string>
#include <vector>

#include "zynta_json.h"

using namespace zynta;

namespace {

int failures = 0;

// Formats a double for a diagnostic message with the classic locale, so the
// message stays readable whatever locale the test runs in.
std::string show(double value) {
    std::ostringstream out;
    out.imbue(std::locale::classic());
    out << std::setprecision(17) << value;
    return out.str();
}

std::string write_double(double value) {
    return json_stringify(Value::make_double(value));
}

void fail(const std::string& message) {
    std::printf("FAIL: %s\n", message.c_str());
    ++failures;
}

// The written number has to be the expected spelling.
void check_spelling(double value, const char* expected) {
    const std::string got = write_double(value);
    if (got != expected) {
        fail("the double " + show(value) + " was written as \"" + got +
             "\", expected \"" + expected + "\"");
    }
}

// The written number has to read back as exactly the same double.
void check_round_trip(double value) {
    const std::string text = write_double(value);
    ValuePtr parsed;
    try {
        parsed = json_parse(text);
    } catch (const std::exception& e) {
        fail("the written number \"" + text + "\" was rejected: " + e.what());
        return;
    }
    if (!parsed || parsed->kind != Value::Kind::Double) {
        fail("the written number \"" + text + "\" did not read back as a number");
        return;
    }
    const double got = json_as_double(parsed);
    if (got != value || std::signbit(got) != std::signbit(value)) {
        fail("the written number \"" + text + "\" read back as " + show(got) +
             ", expected " + show(value));
    }
}

// Turns on a locale whose decimal separator is a comma, so the writer can
// be checked under it. Returns false when the host has no such locale.
bool activate_comma_locale() {
    static const char* candidates[] = {
        "es_ES.UTF-8", "es_ES.utf8", "es_ES",
        "de_DE.UTF-8", "de_DE.utf8", "de_DE",
        "fr_FR.UTF-8", "fr_FR.utf8", "fr_FR",
        "es_MX.UTF-8", "it_IT.UTF-8",
    };
    for (const char* candidate : candidates) {
        if (!std::setlocale(LC_ALL, candidate)) continue;
        // The locale is only useful when it really uses a comma.
        char buf[32];
        std::snprintf(buf, sizeof(buf), "%.1f", 1.5);
        if (std::strcmp(buf, "1,5") == 0) return true;
    }
    std::setlocale(LC_ALL, "C");
    return false;
}

} // namespace

int main() {
    // 1. The shortest spelling that round trips.
    check_spelling(1.5, "1.5");
    check_spelling(0.1, "0.1");
    check_spelling(0.5, "0.5");
    check_spelling(2.25, "2.25");
    check_spelling(-1.5, "-1.5");
    check_spelling(0.0, "0");
    check_spelling(-0.0, "-0");
    // A whole number keeps its plain spelling instead of turning into an
    // exponent, and so does one that is too big for an int64.
    check_spelling(100000.0, "100000");
    check_spelling(1234567.0, "1234567");
    check_spelling(1e16, "10000000000000000");
    check_spelling(1e20, "100000000000000000000");
    check_spelling(1e21, "1e+21");
    // A small number keeps its plain spelling as long as it stays readable.
    check_spelling(0.0001, "0.0001");
    check_spelling(1e-7, "1e-7");
    // A value that needs every digit of a double keeps all of them.
    check_spelling(1.0 / 3.0, "0.3333333333333333");
    check_spelling(2.2250738585072014e-308, "2.2250738585072014e-308");
    check_spelling(5e-324, "5e-324");

    // 2. Every written number reads back as the very same double. A
    //    subnormal is left out on purpose: the parser rejects subnormals by
    //    design (they do not fit the accepted set of the parser), which has
    //    nothing to do with how the writer spells them.
    const double values[] = {
        0.0, -0.0, 1.0, -1.0, 0.1, 0.2, 1.0 / 3.0, 2.0 / 3.0,
        1e-300, 1e300, 1e-7, 1e21, 1.7976931348623157e308,
        123456789.123456789, -987654321.5, 9007199254740992.0,
    };
    for (double value : values) check_round_trip(value);

    // 3. A double inside a document keeps the same spelling.
    {
        auto dict = Value::make_dict({{"price", Value::make_double(12.5)},
                                       {"rate", Value::make_double(0.1)}});
        const std::string text = json_stringify(dict);
        if (text != "{\"price\":12.5,\"rate\":0.1}") {
            fail("the document was written as \"" + text +
                 "\", expected {\"price\":12.5,\"rate\":0.1}");
        }
        auto array = Value::make_array({Value::make_double(1.5),
                                        Value::make_double(0.1)});
        const std::string array_text = json_stringify(array);
        if (array_text != "[1.5,0.1]") {
            fail("the array was written as \"" + array_text +
                 "\", expected [1.5,0.1]");
        }
    }

    // 4. A value that is not a number is still written as null.
    check_spelling(std::nan(""), "null");
    check_spelling(std::numeric_limits<double>::infinity(), "null");
    check_spelling(-std::numeric_limits<double>::infinity(), "null");

    // 5. The spelling does not depend on the locale of the process.
    if (activate_comma_locale()) {
        check_spelling(1.5, "1.5");
        check_spelling(0.1, "0.1");
        check_spelling(-2.25, "-2.25");
        check_round_trip(1.5);
        check_round_trip(0.1);
        const std::string text = write_double(1.5);
        if (text.find(',') != std::string::npos) {
            fail("the written number \"" + text + "\" used a comma as the "
                 "decimal separator");
        }
        // The parser has to read the number back under that locale as well.
        try {
            const double parsed = json_as_double(json_parse("1.5"));
            if (parsed != 1.5) {
                fail("the number 1.5 was read back as " + show(parsed) +
                     " under a locale with a comma decimal separator");
            }
        } catch (const std::exception& e) {
            fail(std::string("the number 1.5 was rejected under a locale with "
                             "a comma decimal separator: ") + e.what());
        }
        std::setlocale(LC_ALL, "C");
    } else {
        // The check must not be skipped where it matters: on CI the locale
        // is installed by the workflow, so a missing one is a broken job,
        // not a reason to pass the test without checking anything.
        if (std::getenv("CI")) {
            fail("no locale with a comma decimal separator is installed, so "
                 "the locale independence of the writer was not checked");
            std::printf("FAIL: the locale check was skipped in CI\n");
            return 1;
        }
        std::printf("note: no locale with a comma decimal separator is "
                    "installed, the locale check was skipped\n");
    }

    if (failures) {
        std::printf("%d check(s) failed\n", failures);
        return 1;
    }
    std::printf("json double writer tests: ok\n");
    return 0;
}
