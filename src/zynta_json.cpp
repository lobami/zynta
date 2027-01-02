// =============================================================================
// zynta — JSON parser & writer
// =============================================================================
// Recursive-descent parser for JSON. Supports the full RFC 8259 grammar (no
// comments, no trailing commas). Errors carry the byte offset so users can
// locate the bad token in their input.

#include "zynta_json.h"

#include <charconv>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <iomanip>
#include <locale>
#include <sstream>
#include <stdexcept>
#include <string>
#include <system_error>
#include <type_traits>
#include <utility>
#include <vector>

#if __has_include(<version>)
#include <version>
#endif

namespace zynta {

// ----- Parser state --------------------------------------------------------
namespace {

// ----- Locale independent number conversion --------------------------------

// Outcome of converting an already validated RFC 8259 number token.
enum class NumConv {
    Ok,
    OutOfRange,  // overflows the double range, or underflows to zero/subnormal
    Invalid      // the conversion itself failed
};

#if defined(__cpp_lib_to_chars) && __cpp_lib_to_chars >= 201611L
#define ZYNTA_JSON_HAS_FP_FROM_CHARS 1
#endif

// The floating point std::to_chars overloads are what the number writer
// uses to produce the shortest spelling that reads back unchanged. libc++
// only gained them in LLVM 20, so the feature test macro alone does not
// decide: the probe below checks the overloads themselves.
#if defined(__cpp_lib_to_chars) && __cpp_lib_to_chars >= 201611L
#define ZYNTA_JSON_HAS_FP_TO_CHARS 1
#endif

// Escape hatch for the test suite: define ZYNTA_JSON_FORCE_FALLBACK to build
// the number handling without the floating point std::from_chars and
// std::to_chars overloads, so the classic-locale stream converter (parser)
// and the classic-locale stream writer are the ones that get exercised.
// The macro has to be undefined *before* the probes below are declared,
// otherwise NumberConverter<true> would still be instantiated and the
// fallback would never be selected.
#if defined(ZYNTA_JSON_FORCE_FALLBACK) && defined(ZYNTA_JSON_HAS_FP_FROM_CHARS)
#undef ZYNTA_JSON_HAS_FP_FROM_CHARS
#endif

#if defined(ZYNTA_JSON_FORCE_FALLBACK) && defined(ZYNTA_JSON_HAS_FP_TO_CHARS)
#undef ZYNTA_JSON_HAS_FP_TO_CHARS
#endif

#if defined(ZYNTA_JSON_HAS_FP_FROM_CHARS)
// Detects whether std::from_chars really provides the floating point
// overloads. libc++ only gained them in LLVM 20 and advertises the
// integral-only feature test macro before that, so the macro alone is not
// enough to decide.
template <typename T>
struct HasFpFromChars {
    template <typename U>
    static auto probe(int)
        -> decltype(std::from_chars(std::declval<const char*>(),
                                    std::declval<const char*>(),
                                    std::declval<U&>(),
                                    std::chars_format::general),
                    std::true_type{});
    template <typename>
    static std::false_type probe(...);
    static constexpr bool value = decltype(probe<T>(0))::value;
};
#endif

#if defined(ZYNTA_JSON_HAS_FP_TO_CHARS)
// Detects whether std::to_chars really provides the floating point
// overloads, for the same reason as the probe above.
template <typename T>
struct HasFpToChars {
    template <typename U>
    static auto probe(int)
        -> decltype(std::to_chars(std::declval<char*>(),
                                  std::declval<char*>(),
                                  std::declval<U>(),
                                  std::chars_format::scientific),
                    std::true_type{});
    template <typename>
    static std::false_type probe(...);
    static constexpr bool value = decltype(probe<T>(0))::value;
};
#endif

// The significand helper lives inside the fallback converter because only
// that converter needs it: when std::from_chars is available the fallback
// is never instantiated and a free function would only trigger an unused
// warning.

// Converts an already validated RFC 8259 number token into a double.
//
// std::stod honours the active LC_NUMERIC locale: under es_ES.utf8 "1.5"
// parses as 1 and "0.1" as 0, so a valid JSON number silently turned into
// the wrong value. std::from_chars is locale independent by definition, and
// the fallback stream is imbued with the classic locale, which always uses
// '.' as the decimal separator.
//
// The accepted set is the one std::stod produced: magnitudes that overflow
// the double range, that underflow to zero, or that land on a subnormal are
// rejected (glibc's strtod reports ERANGE for all three). Such a token is
// valid RFC 8259 and simply does not fit in a double, so it is reported as
// out of range rather than as an invalid number.
template <bool UseFromChars>
struct NumberConverter;

template <>
struct NumberConverter<true> {
    // T is a template parameter so that the overload resolution for
    // std::from_chars happens when this member is instantiated: on a
    // toolchain without the floating point overloads this specialisation is
    // never instantiated at all.
    template <typename T>
    static NumConv convert(const std::string& token, T& out) {
        T value = T(0);
        const char* first = token.data();
        const char* last = first + token.size();
        std::from_chars_result r =
            std::from_chars(first, last, value, std::chars_format::general);
        if (r.ec == std::errc::result_out_of_range) return NumConv::OutOfRange;
        if (r.ec != std::errc{} || r.ptr != last) return NumConv::Invalid;
        // from_chars happily returns subnormal magnitudes while the previous
        // std::stod based conversion rejected them (ERANGE), so the accepted
        // set is kept unchanged here.
        if (std::fpclassify(value) == FP_SUBNORMAL) return NumConv::OutOfRange;
        out = value;
        return NumConv::Ok;
    }
};

template <>
struct NumberConverter<false> {
    // True when the significand of the token (the digits in front of the
    // exponent) holds a non-zero digit, i.e. when the value is not exactly
    // zero. Used to tell an underflow to zero apart from a genuine zero.
    static bool significand_is_nonzero(const std::string& token) {
        for (char c : token) {
            if (c == 'e' || c == 'E') break;
            if (c >= '1' && c <= '9') return true;
        }
        return false;
    }

    template <typename T>
    static NumConv convert(const std::string& token, T& out) {
        std::istringstream in(token);
        in.imbue(std::locale::classic());
        T value = T(0);
        in >> value;
        // The token already passed the grammar check, so a failed extraction
        // can only mean that the value does not fit into a double. This has
        // to be checked before the consumption check below: an overflowing
        // extraction is allowed to leave the stream in an arbitrary state.
        if (in.fail()) return NumConv::OutOfRange;
        // The conversion has to consume the whole token. A leftover
        // character means the stream stopped early, i.e. the token is not a
        // number at all. in_avail() is used instead of the eofbit because
        // an implementation is not required to set eofbit once the last
        // character has been read.
        if (in.rdbuf()->in_avail() != 0) return NumConv::Invalid;
        // An implementation that saturates to +/-infinity instead of
        // failing the extraction still has to be reported as out of range.
        if (std::fpclassify(value) == FP_INFINITE) return NumConv::OutOfRange;
        // An underflow to zero is not always reported as a failure, so it is
        // detected from the value itself.
        if (value == T(0) && significand_is_nonzero(token)) return NumConv::OutOfRange;
        if (std::fpclassify(value) == FP_SUBNORMAL) return NumConv::OutOfRange;
        out = value;
        return NumConv::Ok;
    }
};

// Converts a validated number token, independently of the active locale.
inline NumConv convert_number(const std::string& token, double& out) {
#if defined(ZYNTA_JSON_HAS_FP_FROM_CHARS)
    return NumberConverter<HasFpFromChars<double>::value>::convert(token, out);
#else
    return NumberConverter<false>::convert(token, out);
#endif
}

struct Parser {
    const char* data = nullptr;
    std::size_t len = 0;
    std::size_t pos = 0;
    // How many containers (objects/arrays) are currently open. The parser
    // is a recursive descent parser, so the nesting depth of the document
    // is the recursion depth of the parser.
    int depth = 0;

    // The maximum nesting depth a document may have.
    //
    // RFC 8259 does not fix a limit, but it recommends that an
    // implementation set one: a recursive descent parser turns the
    // nesting depth of the document into the call depth of the parser, so
    // a document with a few hundred thousand nested arrays exhausted the
    // stack and killed the whole process with a stack overflow. A client
    // that could send such a document (a JSON request body, for example)
    // could therefore take the server down, and it did so without any
    // diagnostic.
    //
    // 512 is far deeper than any document a client sends on purpose and
    // shallow enough that the parser stack stays small.
    static constexpr int kMaxDepth = 512;

    explicit Parser(const char* d, std::size_t n) : data(d), len(n) {}

    [[noreturn]] void fail(const std::string& msg) {
        throw std::runtime_error("json parse error at byte " +
                                 std::to_string(pos) + ": " + msg);
    }

    bool eof() const { return pos >= len; }

    // A UTF-16 surrogate half on its own has no UTF-8 encoding. RFC 8259
    // lets a document spell one out ("\\ud83d" alone), but a byte string
    // cannot hold it, so an unpaired surrogate is replaced by U+FFFD
    // (EF BF BD) instead of being encoded into the invalid three byte
    // sequence ED A0 BD. Producers like JavaScript's JSON.stringify and
    // Python's json.dumps do emit lone surrogates, so the document stays
    // parseable and only the broken code point is substituted.
    static const unsigned kReplacementChar = 0xFFFD;

    static bool is_high_surrogate(unsigned cp) {
        return cp >= 0xD800 && cp <= 0xDBFF;
    }
    static bool is_low_surrogate(unsigned cp) {
        return cp >= 0xDC00 && cp <= 0xDFFF;
    }

    // Appends one code point to `s` as UTF-8. The code point has to be a
    // legal scalar value: a surrogate half is not one, so the caller has
    // to resolve it before it gets here.
    static void append_utf8(std::string& s, unsigned cp) {
        if (cp < 0x80) {
            s += (char)cp;
        } else if (cp < 0x800) {
            s += (char)(0xC0 | (cp >> 6));
            s += (char)(0x80 | (cp & 0x3F));
        } else if (cp < 0x10000) {
            s += (char)(0xE0 | (cp >> 12));
            s += (char)(0x80 | ((cp >> 6) & 0x3F));
            s += (char)(0x80 | (cp & 0x3F));
        } else {
            s += (char)(0xF0 | (cp >> 18));
            s += (char)(0x80 | ((cp >> 12) & 0x3F));
            s += (char)(0x80 | ((cp >> 6) & 0x3F));
            s += (char)(0x80 | (cp & 0x3F));
        }
    }

    // Reads the four hex digits of a \\u escape at the current position and
    // returns the code unit they spell.
    unsigned read_hex4() {
        if (pos + 4 > len) fail("bad \\u escape");
        unsigned cp = 0;
        for (int i = 0; i < 4; ++i) {
            char h = data[pos + i];
            cp <<= 4;
            if (h >= '0' && h <= '9') cp |= (h - '0');
            else if (h >= 'a' && h <= 'f') cp |= (h - 'a' + 10);
            else if (h >= 'A' && h <= 'F') cp |= (h - 'A' + 10);
            else fail("bad hex digit in \\u escape");
        }
        pos += 4;
        return cp;
    }

    // RFC 8259 numbers use exactly the ASCII digits '0'..'9'. Deliberately
    // not std::isdigit, which honours the active C locale.
    static bool is_digit(char c) { return c >= '0' && c <= '9'; }

    // ASCII letters only. Used to quote a whole word-like offending token
    // ("Infinity", "NaN") in the diagnostic, without pulling in the locale
    // dependent <cctype> classification.
    static bool is_alpha(char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
    }
    char peek() const { return data[pos]; }
    char next() {
        if (eof()) fail("unexpected end of input");
        return data[pos++];
    }
    static bool is_ws(char c) {
        return c == ' ' || c == '\t' || c == '\n' || c == '\r';
    }
    void skip_ws() {
        while (!eof()) {
            char c = data[pos];
            if (is_ws(c)) ++pos;
            else break;
        }
    }
    bool match(char c) {
        skip_ws();
        if (!eof() && data[pos] == c) { ++pos; return true; }
        return false;
    }
    void expect(char c) {
        skip_ws();
        if (eof() || data[pos] != c) {
            fail(std::string("expected '") + c + "'");
        }
        ++pos;
    }

    ValuePtr parse_value() {
        skip_ws();
        if (eof()) fail("expected value");
        char c = peek();
        if (c == '{') return parse_object();
        if (c == '[') return parse_array();
        if (c == '"') return Value::make_string(parse_string());
        if (c == 't' || c == 'f') return parse_bool();
        if (c == 'n') return parse_null();
        // A ']' or ',' here is a misplaced token (e.g. the trailing comma of
        // "[1,]"), not a malformed number, so report it as such instead of
        // blaming the number grammar.
        if (c == ']' || c == ',' || c == '}') {
            fail(std::string("unexpected character '") + c + "'");
        }
        return Value::make_double(parse_number());
    }

    ValuePtr parse_object() {
        enter_container();
        expect('{');
        Dict d;
        skip_ws();
        if (match('}')) {
            leave_container();
            return Value::make_dict(std::move(d));
        }
        while (true) {
            skip_ws();
            if (eof() || peek() != '"') fail("expected string key");
            std::string k = parse_string();
            expect(':');
            ValuePtr v = parse_value();
            d.emplace(std::move(k), std::move(v));
            skip_ws();
            if (match(',')) continue;
            expect('}');
            break;
        }
        leave_container();
        return Value::make_dict(std::move(d));
    }

    ValuePtr parse_array() {
        enter_container();
        expect('[');
        std::vector<ValuePtr> a;
        skip_ws();
        if (match(']')) {
            leave_container();
            return Value::make_array(std::move(a));
        }
        while (true) {
            a.push_back(parse_value());
            skip_ws();
            if (match(',')) continue;
            expect(']');
            break;
        }
        leave_container();
        return Value::make_array(std::move(a));
    }

    // Opens a container. A document that nests deeper than the limit is
    // rejected instead of being allowed to overflow the stack.
    void enter_container() {
        if (depth >= kMaxDepth) {
            fail("maximum nesting depth of " + std::to_string(kMaxDepth) +
                 " exceeded");
        }
        ++depth;
    }

    void leave_container() { --depth; }

    std::string parse_string() {
        expect('"');
        std::string s;
        while (true) {
            if (eof()) fail("unterminated string");
            char c = next();
            if (c == '"') break;
            if (c == '\\') {
                if (eof()) fail("bad escape");
                char e = next();
                switch (e) {
                    case '"':  s += '"';  break;
                    case '\\': s += '\\'; break;
                    case '/':  s += '/';  break;
                    case 'b':  s += '\b'; break;
                    case 'f':  s += '\f'; break;
                    case 'n':  s += '\n'; break;
                    case 'r':  s += '\r'; break;
                    case 't':  s += '\t'; break;
                    case 'u': {
                        // A \\u escape spells a UTF-16 code unit. A code
                        // point outside the Basic Multilingual Plane needs
                        // two of them: a high surrogate followed by a low
                        // surrogate. The pair is one code point and has to
                        // be encoded as one four byte UTF-8 sequence.
                        unsigned cp = read_hex4();
                        if (is_high_surrogate(cp)) {
                            // Look ahead for the low surrogate. The
                            // backslash and the 'u' have to follow right
                            // away, with nothing in between.
                            if (pos + 2 <= len && data[pos] == '\\' &&
                                data[pos + 1] == 'u') {
                                const std::size_t esc_pos = pos;
                                pos += 2;
                                unsigned lo = read_hex4();
                                if (is_low_surrogate(lo)) {
                                    // The two halves describe one code
                                    // point: 0x10000 + (high - 0xD800) * 0x400
                                    // + (low - 0xDC00).
                                    cp = 0x10000u +
                                          ((cp - 0xD800u) << 10) +
                                          (lo - 0xDC00u);
                                } else {
                                    // The high surrogate was not followed by
                                    // a low one, so neither half is usable.
                                    // Put the second escape back and let the
                                    // loop read it again on its own.
                                    pos = esc_pos;
                                    cp = kReplacementChar;
                                }
                            } else {
                                cp = kReplacementChar;
                            }
                        } else if (is_low_surrogate(cp)) {
                            // A low surrogate without a high one in front of
                            // it stands for no code point at all.
                            cp = kReplacementChar;
                        }
                        append_utf8(s, cp);
                        break;
                    }
                    default: fail("unknown escape");
                }
            } else {
                s += c;
            }
        }
        return s;
    }

    ValuePtr parse_bool() {
        if (pos + 4 <= len && std::memcmp(data + pos, "true", 4) == 0) {
            pos += 4; return Value::make_bool(true);
        }
        if (pos + 5 <= len && std::memcmp(data + pos, "false", 5) == 0) {
            pos += 5; return Value::make_bool(false);
        }
        fail("expected true or false");
    }

    ValuePtr parse_null() {
        if (pos + 4 <= len && std::memcmp(data + pos, "null", 4) == 0) {
            pos += 4; return Value::make_null();
        }
        fail("expected null");
    }

    double parse_number() {
        // RFC 8259 number grammar:
        //   number = [ minus ] int [ frac ] [ exp ]
        //   int    = zero / ( digit1-9 *DIGIT )
        //   frac   = "." 1*DIGIT
        //   exp    = ("e" / "E") [ minus / plus ] 1*DIGIT
        //
        // We scan the token ourselves instead of letting a conversion routine
        // pick out a valid prefix: std::stod converts the longest prefix it
        // understands and ignores the rest, so "1.2.3" used to parse as 1.2 and
        // "1e5e5" as 100000 — a malformed number was accepted with the wrong
        // value and no diagnostic at all. The scan below accepts exactly the
        // grammar above and stops at the first character that cannot extend
        // it; the terminator check then rejects anything that may not follow
        // a number.
        //
        // The conversion that follows is locale independent (see
        // convert_number) and keeps the accepted set of the previous
        // std::stod based implementation: magnitudes that overflow the double
        // range, that underflow to zero, or that land on a subnormal are
        // rejected. Such a token is valid RFC 8259, it just does not fit in a
        // double, and that is reported as "number out of range" instead of as
        // an invalid number.
        const std::size_t start = pos;

        // Reports the malformed token: everything scanned so far, plus the
        // run of number-ish characters that follows, so the message quotes
        // the whole offending token rather than just its first character.
        auto invalid = [&](const char* why) {
            std::size_t e = pos;
            if (e < len) {
                ++e;
                // The scan also covers ASCII letters, so a word-like token
                // ("Infinity", "NaN", "inf") is quoted in full instead of
                // being cut off after its first character.
                while (e < len && (is_digit(data[e]) || is_alpha(data[e]) ||
                                   data[e] == '.' || data[e] == 'e' ||
                                   data[e] == 'E' || data[e] == '+' ||
                                   data[e] == '-')) {
                    ++e;
                }
            }
            std::string tok(data + start, e - start);
            fail("invalid number '" + tok + "': " + why);
        };

        if (!eof() && peek() == '-') ++pos;

        // int — a leading zero stands alone: no further digit may follow it.
        if (eof() || !is_digit(peek())) invalid("expected a digit");
        if (peek() == '0') {
            ++pos;
            if (!eof() && is_digit(peek())) invalid("leading zeros are not allowed");
        } else {
            while (!eof() && is_digit(peek())) ++pos;
        }

        // frac
        if (!eof() && peek() == '.') {
            ++pos;
            if (eof() || !is_digit(peek())) invalid("expected a digit after '.'");
            while (!eof() && is_digit(peek())) ++pos;
        }

        // exp
        if (!eof() && (peek() == 'e' || peek() == 'E')) {
            ++pos;
            if (!eof() && (peek() == '+' || peek() == '-')) ++pos;
            if (eof() || !is_digit(peek())) invalid("expected a digit in the exponent");
            while (!eof() && is_digit(peek())) ++pos;
        }

        // Only whitespace, ',', '}' and ']' may follow a number.
        if (!eof()) {
            const char c = peek();
            if (!is_ws(c) && c != ',' && c != '}' && c != ']') {
                invalid("unexpected character after number");
            }
        }

        const std::string n(data + start, pos - start);
        double value = 0.0;
        const NumConv conv = convert_number(n, value);
        if (conv == NumConv::OutOfRange) {
            // The token is valid RFC 8259, it does not fit into a double.
            fail("number out of range: '" + n + "'");
        }
        if (conv == NumConv::Invalid) {
            fail("invalid number '" + n + "'");
        }
        return value;
    }
};

} // namespace

// ----- Public API ----------------------------------------------------------

ValuePtr json_parse(const char* data, std::size_t len) {
    Parser p(data, len);
    ValuePtr v = p.parse_value();
    p.skip_ws();
    if (!p.eof()) p.fail("trailing data after JSON value");
    return v;
}

ValuePtr json_parse(const std::string& text) {
    return json_parse(text.data(), text.size());
}

// ----- Writer --------------------------------------------------------------
namespace {

void write_string(std::string& out, const std::string& s) {
    out += '"';
    for (char c : s) {
        switch (c) {
            case '"':  out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n";  break;
            case '\r': out += "\\r";  break;
            case '\t': out += "\\t";  break;
            case '\b': out += "\\b";  break;
            case '\f': out += "\\f";  break;
            default:
                if ((unsigned char)c < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", (unsigned char)c);
                    out += buf;
                } else {
                    out += c;
                }
        }
    }
    out += '"';
}

void write_indent(std::string& out, int depth) {
    for (int i = 0; i < depth; ++i) out += "  ";
}

// ----- Number writing ------------------------------------------------------

// A double is written as the shortest JSON number that reads back as exactly
// the same double.
//
// The writer used std::snprintf(buf, "%.17g", d), and that had two problems:
//
//   * std::snprintf honours the active LC_NUMERIC locale. Under es_ES.utf8
//     the decimal separator is ',', so the writer produced "1,5", which is
//     not JSON at all, and every client that parsed the answer rejected it.
//   * "%.17g" always writes 17 significant digits, so 0.1 came out as
//     "0.10000000000000001" even though "0.1" says exactly the same thing.
//
// The digits now come from std::to_chars, which is locale independent by
// definition and writes the shortest spelling that round trips. On a
// toolchain without the floating point overloads the classic-locale stream
// below takes over: the stream is imbued with the classic locale, so the
// decimal separator is always '.', and the precision is raised until the
// value reads back unchanged.
//
// The notation follows the one JavaScript uses: a fixed spelling while the
// decimal point stays where a human can read it (an exponent between -6 and
// 20) and the scientific spelling outside of it. That keeps 100000 at
// "100000" instead of turning it into "1e+05". A negative zero is the one
// exception: it keeps its sign ("-0"), because that is the spelling that
// reads back as the very same double.

// The significant digits of a value and the exponent of its scientific
// spelling: the value is 1.23 * 10^exponent for the digits "123".
struct Scientific {
    std::string digits;
    int exponent = 0;
};

// Splits a scientific spelling such as "-1.25e+03" into its digits and its
// exponent. The exponent is the one of the printed form, so "1.25e+03" has
// the digits "125" and the exponent 3.
inline bool split_scientific(const std::string& text, Scientific& out) {
    const std::size_t e = text.find('e');
    if (e == std::string::npos) return false;
    const std::string mantissa = text.substr(0, e);
    const char* exponent_text = text.c_str() + e + 1;
    char* end = nullptr;
    const long exponent = std::strtol(exponent_text, &end, 10);
    if (end == exponent_text || *end != '\0') return false;
    if (exponent < -100000L || exponent > 100000L) return false;
    std::string digits;
    for (char c : mantissa) {
        if (c == '.') continue;
        if (c < '0' || c > '9') return false;
        digits += c;
    }
    // Trailing zeros carry no information: "1.500e+03" and "1.5e+03" are
    // the same value.
    while (digits.size() > 1 && digits.back() == '0') digits.pop_back();
    if (digits.empty()) return false;
    out.digits = digits;
    out.exponent = static_cast<int>(exponent);
    return true;
}

// Reads a number back with the classic locale, so the check never depends
// on the locale of the process.
inline bool reads_back_as(const std::string& text, double expected) {
    std::istringstream in(text);
    in.imbue(std::locale::classic());
    double got = 0.0;
    in >> got;
    if (in.fail()) return false;
    return got == expected && std::signbit(got) == std::signbit(expected);
}

// Computes the shortest spelling of a value that reads back unchanged.
// The template parameter selects the conversion, so the floating point
// std::to_chars overloads are only mentioned in a branch that is never
// instantiated on a toolchain without them.
template <bool UseToChars>
struct ShortestDigits;

template <>
struct ShortestDigits<true> {
    template <typename T>
    static bool compute(T value, Scientific& out) {
        char buf[64];
        std::to_chars_result r =
            std::to_chars(buf, buf + sizeof(buf), value,
                          std::chars_format::scientific);
        if (r.ec != std::errc{}) return false;
        return split_scientific(std::string(buf, r.ptr), out);
    }
};

template <>
struct ShortestDigits<false> {
    template <typename T>
    static bool compute(T value, Scientific& out) {
        // The classic locale keeps the decimal separator a '.', whatever
        // locale the process runs in. The precision is raised until the
        // value reads back unchanged, which is the shortest spelling that
        // round trips.
        for (int precision = 1; precision <= 17; ++precision) {
            std::ostringstream text;
            text.imbue(std::locale::classic());
            text << std::scientific << std::setprecision(precision - 1) << value;
            const std::string spelling = text.str();
            if (!reads_back_as(spelling, value)) continue;
            if (split_scientific(spelling, out)) return true;
        }
        // No precision read the value back. That happens for a subnormal on
        // a platform whose stream refuses an underflowed result. The full
        // precision of a double is used then: it is not the shortest
        // spelling, but it is a spelling that reads back as the same value.
        std::ostringstream text;
        text.imbue(std::locale::classic());
        text << std::scientific << std::setprecision(16) << value;
        return split_scientific(text.str(), out);
    }
};

inline bool shortest_digits(double value, Scientific& out) {
#if defined(ZYNTA_JSON_HAS_FP_TO_CHARS)
    return ShortestDigits<HasFpToChars<double>::value>::compute(value, out);
#else
    return ShortestDigits<false>::compute(value, out);
#endif
}

// Formats a double as a JSON number.
inline std::string format_double(double value) {
    if (std::isnan(value) || std::isinf(value)) return "null";
    const bool negative = std::signbit(value);
    Scientific scientific;
    if (!shortest_digits(std::fabs(value), scientific)) {
        // The shortest spelling is always found, but a plain classic-locale
        // spelling is a better answer than an empty string if it ever is
        // not.
        std::ostringstream text;
        text.imbue(std::locale::classic());
        text << std::scientific << std::setprecision(16) << value;
        return (negative ? "-" : "") + text.str();
    }
    const std::string& digits = scientific.digits;
    const int count = static_cast<int>(digits.size());
    const int exponent = scientific.exponent;
    std::string out;
    if (negative) out += '-';
    if (exponent >= -6 && exponent <= 20) {
        if (exponent >= count - 1) {
            // 100000 -> "100000"
            out += digits;
            out.append(static_cast<std::size_t>(exponent - (count - 1)), '0');
        } else if (exponent >= 0) {
            // 123456789.12345679 -> "123456789.12345679"
            out += digits.substr(0, static_cast<std::size_t>(exponent + 1));
            out += '.';
            out += digits.substr(static_cast<std::size_t>(exponent + 1));
        } else {
            // 0.1 -> "0.1"
            out += "0.";
            out.append(static_cast<std::size_t>(-exponent - 1), '0');
            out += digits;
        }
    } else {
        // 1e+21 -> "1e+21", 1e-7 -> "1e-7"
        out += digits.substr(0, 1);
        if (count > 1) {
            out += '.';
            out += digits.substr(1);
        }
        out += 'e';
        out += (exponent >= 0 ? '+' : '-');
        out += std::to_string(exponent >= 0 ? exponent : -exponent);
    }
    return out;
}

void write_value(std::string& out, const ValuePtr& v, JsonStyle style, int depth) {
    if (!v) { out += "null"; return; }
    switch (v->kind) {
        case Value::Kind::Null:   out += "null"; break;
        case Value::Kind::Bool:   out += std::get<bool>(v->data) ? "true" : "false"; break;
        case Value::Kind::Int:    out += std::to_string(std::get<int64_t>(v->data)); break;
        case Value::Kind::Double: {
            out += format_double(std::get<double>(v->data));
            break;
        }
        case Value::Kind::String:
            write_string(out, std::get<std::string>(v->data));
            break;
        case Value::Kind::Array: {
            const auto& a = std::get<std::vector<ValuePtr>>(v->data);
            if (a.empty()) { out += "[]"; break; }
            out += '[';
            if (style == JsonStyle::Pretty) out += '\n';
            for (std::size_t i = 0; i < a.size(); ++i) {
                if (style == JsonStyle::Pretty) write_indent(out, depth + 1);
                write_value(out, a[i], style, depth + 1);
                if (i + 1 < a.size()) out += ',';
                if (style == JsonStyle::Pretty) out += '\n';
            }
            if (style == JsonStyle::Pretty) write_indent(out, depth);
            out += ']';
            break;
        }
        case Value::Kind::Dict: {
            const auto& d = std::get<Dict>(v->data);
            if (d.empty()) { out += "{}"; break; }
            out += '{';
            if (style == JsonStyle::Pretty) out += '\n';
            std::size_t i = 0;
            for (const auto& [k, val] : d) {
                if (style == JsonStyle::Pretty) write_indent(out, depth + 1);
                write_string(out, k);
                out += (style == JsonStyle::Pretty) ? ": " : ":";
                write_value(out, val, style, depth + 1);
                if (++i < d.size()) out += ',';
                if (style == JsonStyle::Pretty) out += '\n';
            }
            if (style == JsonStyle::Pretty) write_indent(out, depth);
            out += '}';
            break;
        }
    }
}

} // namespace

std::string json_stringify(const ValuePtr& v, JsonStyle style) {
    std::string out;
    out.reserve(64);
    write_value(out, v, style, 0);
    return out;
}

} // namespace zynta
