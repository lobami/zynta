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
#include <cstdio>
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

    // --- the error still carries the byte offset -------------------------
    try {
        json_parse("{\"n\":01}");
        std::printf("FAIL: json_parse(\"{\\\"n\\\":01}\") should have been rejected\n");
        ++failures;
    } catch (const std::runtime_error& e) {
        std::string msg = e.what();
        if (msg.find("byte") == std::string::npos) {
            std::printf("FAIL: error message lost the byte offset: %s\n", msg.c_str());
            ++failures;
        }
    }

    if (failures) {
        std::printf("json number tests: %d failure(s)\n", failures);
        return 1;
    }
    std::printf("json number tests ok\n");
    return 0;
}
