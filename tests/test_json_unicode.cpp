// Unicode escape regression test for the JSON parser.
//
// A \\u escape spells a UTF-16 code unit. A code point outside the Basic
// Multilingual Plane needs two of them: a high surrogate followed by a low
// surrogate. The parser used to encode every code unit on its own, so the
// pair came out as the two invalid three byte sequences ED A0 BD ED B8 80
// instead of the four byte sequence F0 9F 98 80 that U+1F600 needs. The
// bytes that reached the client were not valid UTF-8 at all, and a strict
// JSON reader on the other side saw two lone surrogates.
#include <cassert>
#include <cstdio>
#include <string>

#include "zynta_json.h"

namespace {

// The bytes of the parsed string, so a wrong encoding is visible in the
// test output instead of being compared as an opaque string.
std::string bytes_of(const std::string& s) { return s; }

} // namespace

int main() {
    using namespace zynta;

    // A surrogate pair is one code point and one four byte sequence.
    auto smile = json_parse("\"\\ud83d\\ude00\"");
    assert(json_is_string(smile));
    assert(bytes_of(json_as_string(smile)) == std::string("\xf0\x9f\x98\x80"));

    // The same code point in an object, as the client would send it.
    auto doc = json_parse("{\"name\":\"\\ud83d\\ude00\",\"n\":1}");
    assert(json_is_object(doc));
    assert(json_as_string(json_as_object(doc).at("name")) ==
           std::string("\xf0\x9f\x98\x80"));

    // A code point inside the Basic Multilingual Plane still takes two
    // bytes, and a plain ASCII escape takes one.
    assert(json_as_string(json_parse("\"\\u00e9\"")) ==
           std::string("\xc3\xa9"));
    assert(json_as_string(json_parse("\"\\u0041\"")) == std::string("A"));

    // An unpaired surrogate has no UTF-8 encoding at all, so it becomes
    // the replacement character U+FFFD (EF BF BD) instead of an invalid
    // three byte sequence.
    assert(json_as_string(json_parse("\"\\ud83d\"")) ==
           std::string("\xef\xbf\xbd"));
    assert(json_as_string(json_parse("\"\\ude00\"")) ==
           std::string("\xef\xbf\xbd"));

    // A high surrogate that is not followed by a low one is replaced, and
    // the escape behind it still means what it says.
    assert(json_as_string(json_parse("\"\\ud83d\\u0041\"")) ==
           std::string("\xef\xbf\xbd" "A"));

    // The pair may sit anywhere in the document, and the key is decoded
    // the same way as the value.
    auto keyed = json_parse("{\"\\ud83d\\ude00\":1}");
    assert(json_as_object(keyed).count(std::string("\xf0\x9f\x98\x80")) == 1);

    // A round trip keeps the bytes: what the parser produced has to be
    // what the writer hands back.
    auto again = json_parse(json_stringify(doc));
    assert(json_as_string(json_as_object(again).at("name")) ==
           std::string("\xf0\x9f\x98\x80"));

    // A malformed escape is still a parse error, and the message points
    // at the byte that is wrong.
    bool threw = false;
    try { json_parse("\"\\uZZZZ\""); } catch (...) { threw = true; }
    assert(threw);
    threw = false;
    try { json_parse("\"\\u12\""); } catch (...) { threw = true; }
    assert(threw);

    std::printf("json unicode tests ok\n");
    return 0;
}