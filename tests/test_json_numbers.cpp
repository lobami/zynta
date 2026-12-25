// Regression test: the JSON number parser must enforce the RFC 8259 number
// grammar instead of accepting the longest valid prefix of a malformed token.
//
// Before the fix, parse_number() handed the scanned token to std::stod, which
// converts only the prefix it understands and ignores the rest. Malformed
// numbers were therefore accepted silently and with the wrong value:
//   "+5"    -> 5        "01"    -> 1        ".5"   -> 0.5
//   "1."    -> 1        "1.2.3" -> 1.2      "1e5e5" -> 100000
// The parser now rejects every one of them with a positioned error, and every
// valid number keeps the exact double it had before.
#include <cmath>
#include <cstdio>
#include <exception>
#include <locale>
#include <sstream>
#include <stdexcept>
#include <string>

#include "zynta_json.h"

using namespace zynta;

namespace {

int failures = 0;

// Parses `text` and reports whether the parser rejected it.
bool rejects(const std::string& text) {
    try {
        json_parse(text);
    } catch (const std::runtime_error&) {
        return true;
    } catch (...) {
        return false;
    }
    return false;
}

// Parses `text` as a bare number and returns its value.
double number(const std::string& text) {
    auto v = json_parse(text);
    if (!v || v->kind != Value::Kind::Double) {
        std::printf("FAIL: json_parse(\"%s\") did not yield a number\n", text.c_str());
        ++failures;
        return 0.0;
    }
    return json_as_double(v);
}

void check_rejects(const char* text) {
    if (!rejects(text)) {
        std::printf("FAIL: json_parse(\"%s\") should have been rejected\n", text);
        ++failures;
    }
}

// Parses `text` and reports the error message, or an empty string when the
// parser accepted it.
std::string error_message(const std::string& text) {
    try {
        json_parse(text);
    } catch (const std::runtime_error& e) {
        return e.what();
    } catch (...) {
        return "<not a std::runtime_error>";
    }
    return std::string();
}

// Checks that `text` is rejected and that the error mentions `needle`.
void check_rejects_with(const char* text, const char* needle) {
    const std::string msg = error_message(text);
    if (msg.empty()) {
        std::printf("FAIL: json_parse(\"%s\") should have been rejected\n", text);
        ++failures;
        return;
    }
    if (msg.find(needle) == std::string::npos) {
        std::printf("FAIL: json_parse(\"%s\") error \"%s\" does not mention \"%s\"\n",
                    text, msg.c_str(), needle);
        ++failures;
    }
}

// Formats a double with the classic locale, so the diagnostic stays readable
// even when the test itself runs under a locale that uses ',' as the decimal
// separator (printf and %a are both locale dependent).
std::string format_double(double value) {
    std::ostringstream os;
    os.imbue(std::locale::classic());
    os << value;
    return os.str();
}

void check_value(const char* text, double expected) {
    double got = number(text);
    if (got != expected) {
        std::printf("FAIL: json_parse(\"%s\") = %.17g, expected %.17g\n",
                    text, got, expected);
        ++failures;
    }
}

} // namespace

int main() {
    // --- malformed number tokens must be rejected ------------------------
    const char* malformed[] = {
        "+5",       // leading plus
        "01",       // leading zero
        "007",      // leading zeros
        ".5",       // no integer part
        "1.",       // no fractional digits
        "1.2.3",    // extra decimal point
        "1e5e5",    // extra exponent
        "1e",       // exponent without digits
        "1e+",      // exponent sign without digits
        "1.2e",     // exponent without digits after a fraction
        "--1",      // double minus
        "1 2",      // two numbers, no separator
    };
    for (const char* text : malformed) check_rejects(text);

    // The same malformed tokens must be rejected inside containers, where
    // they used to be accepted with a silently wrong value.
    check_rejects("[01]");
    check_rejects("[1.2.3]");
    check_rejects("{\"n\":01}");
    check_rejects("{\"n\":1.}");
    check_rejects("{\"n\":+5}");

    // Two numbers inside a container need a separator as well.
    check_rejects("[1 2]");
    check_rejects("[1,2 3]");
    check_rejects("{\"a\":1 2}");
    check_rejects("{\"a\":1,\"b\":2 3}");

    // --- a misplaced ',' or ']' is reported as such ----------------------
    check_rejects_with("[1,]", "unexpected character");
    check_rejects_with("[1,2,]", "unexpected character");
    check_rejects_with("]", "unexpected character");
    check_rejects_with(",", "unexpected character");

    // --- the range policy is pinned --------------------------------------
    // These tokens are valid RFC 8259 numbers that do not fit into a double.
    // They stay rejected, but the message says "out of range" instead of
    // pretending that the token itself is invalid.
    const char* out_of_range[] = {
        "1e400",                             // overflow
        "1e309",                             // overflow
        "1e-400",                            // underflow to zero
        "1e-323",                            // underflow to a subnormal
        "5e-324",                            // smallest subnormal
        "1e-310",                            // subnormal
        "4.9406564584124654e-324",           // smallest positive subnormal
        "2.2250738585072011e-308",           // just below the smallest normal
    };
    for (const char* text : out_of_range) {
        check_rejects(text);
        check_rejects_with(text, "out of range");
    }

    // A grammar error keeps the "invalid number" wording.
    check_rejects_with("01", "invalid number");
    check_rejects_with("1.2.3", "invalid number");

    // --- word-like offending tokens are quoted in full -------------------
    // The diagnostic used to cut the token off after its first character
    // ("Infinity" -> "invalid number 'I'"), which made it impossible to
    // tell what was actually rejected.
    check_rejects_with("Infinity", "invalid number 'Infinity'");
    check_rejects_with("-Infinity", "invalid number '-Infinity'");
    check_rejects_with("NaN", "invalid number 'NaN'");
    check_rejects_with("inf", "invalid number 'inf'");
    check_rejects_with("1e5e5", "invalid number '1e5e5'");
    check_rejects_with("0x1", "invalid number '0x1'");

    // Numbers that just fit into a double are still accepted.
    check_value("2.2250738585072014e-308", 2.2250738585072014e-308);
    check_value("1.7976931348623157e308", 1.7976931348623157e308);
    check_value("0e999999", 0.0);

    // --- valid numbers must keep their exact value ----------------------
    check_value("0", 0.0);
    check_value("-0", -0.0);
    check_value("1", 1.0);
    check_value("-1", -1.0);
    check_value("1.5", 1.5);
    check_value("-1.5", -1.5);
    check_value("0.1", 0.1);
    check_value("1e5", 100000.0);
    check_value("1E+5", 100000.0);
    check_value("1e-5", 0.00001);
    check_value("-2.5e-3", -0.0025);
    check_value("1.5e300", 1.5e300);
    check_value("123456789012345678901234567890", 1.2345678901234568e+29);

    // A number may be followed by whitespace, ',', '}' or ']'.
    check_value("1 ", 1.0);

    // Numbers inside arrays and objects keep working.
    auto arr = json_parse("[1, 2, 3]");
    const auto& a = json_as_array(arr);
    if (a.size() != 3 || json_as_double(a[2]) != 3.0) {
        std::printf("FAIL: json_parse(\"[1, 2, 3]\") did not yield [1, 2, 3]\n");
        ++failures;
    }

    auto obj = json_parse(R"({"a":1,"b":-2.5,"c":[1e2,0.25]})");
    const auto& d = json_as_object(obj);
    const auto& c = json_as_array(d.at("c"));
    if (json_as_double(d.at("a")) != 1.0 || json_as_double(d.at("b")) != -2.5 ||
        c.size() != 2 || json_as_double(c[0]) != 100.0 || json_as_double(c[1]) != 0.25) {
        std::printf("FAIL: json_parse(\"{\\\"a\\\":1,...}\") did not yield the expected values\n");
        ++failures;
    }

    // --- the sign of a negative zero survives ----------------------------
    if (!std::signbit(number("-0"))) {
        std::printf("FAIL: json_parse(\"-0\") lost the sign of the zero\n");
        ++failures;
    }
    if (std::signbit(number("0"))) {
        std::printf("FAIL: json_parse(\"0\") must not be negative\n");
        ++failures;
    }

    // --- the error still carries the byte offset -------------------------
    {
        const std::string msg = error_message("{\"n\":01}");
        if (msg.find("byte 6") == std::string::npos) {
            std::printf("FAIL: expected \"byte 6\" in the error, got: %s\n", msg.c_str());
            ++failures;
        }
    }

    // --- parsing does not depend on the active locale --------------------
    // std::stod honours LC_NUMERIC: once the C locale uses ',' as the decimal
    // separator, "1.5" used to parse as 1 and "0.1" as 0, and valid numbers
    // such as 1.7976931348623157e308 were rejected outright. The parser must
    // return the same values whatever the locale is.
    {
        bool available = true;
        try {
            std::locale probe("es_ES.utf8");
        } catch (const std::exception&) {
            available = false;
        }
        if (!available) {
            std::printf("skip: the es_ES.utf8 locale is not installed\n");
        } else {
            // std::locale::global() calls setlocale(LC_ALL, ...), which is
            // what switches the decimal separator of the C locale.
            const std::locale previous = std::locale::global(std::locale("es_ES.utf8"));
            struct Restore {
                std::locale previous;
                ~Restore() { std::locale::global(previous); }
            } restore{previous};

            struct Case {
                const char* text;
                double expected;
            };
            const Case cases[] = {
                {"1.5", 1.5},
                {"-1.5", -1.5},
                {"0.1", 0.1},
                {"1e5", 100000.0},
                {"-2.5e-3", -0.0025},
                {"1.5e300", 1.5e300},
                {"123456789012345678901234567890", 1.2345678901234568e+29},
                {"2.2250738585072014e-308", 2.2250738585072014e-308},
                {"1.7976931348623157e308", 1.7976931348623157e308},
            };
            for (const Case& c : cases) {
                const double got = number(c.text);
                if (got != c.expected) {
                    std::printf("FAIL (es_ES.utf8): json_parse(\"%s\") = %s, expected %s\n",
                                c.text, format_double(got).c_str(),
                                format_double(c.expected).c_str());
                    ++failures;
                }
            }
        }
    }

    if (failures) {
        std::printf("json number tests: %d failure(s)\n", failures);
        return 1;
    }
    std::printf("json number tests ok\n");
    return 0;
}
