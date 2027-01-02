// =============================================================================
// zynta - JSON nesting depth regression tests
// =============================================================================
// The JSON parser is a recursive descent parser, so the nesting depth of a
// document is the recursion depth of the parser. Without a limit a document
// with a few hundred thousand nested arrays exhausted the stack and killed
// the process with a stack overflow, so a client that could send such a
// document (a JSON request body, for example) could take the server down.
//
// Covered:
//   * a document at the nesting limit is still parsed
//   * a document deeper than the limit is rejected with a clear error
//     instead of overflowing the stack
//   * the limit counts every container, not only the arrays
//   * a rejected document leaves the parser usable (the error is a normal
//     parse error, not a broken state)
// =============================================================================

#include <cassert>
#include <cstdio>
#include <stdexcept>
#include <string>

#include "zynta_json.h"

namespace {

// Builds a document of "depth" nested arrays with the innermost one
// holding a single number.
std::string nested_array(int depth) {
    std::string s(depth, '[');
    s += "1";
    s.append(depth, ']');
    return s;
}

// Builds a document of "depth" nested objects.
std::string nested_object(int depth) {
    std::string s;
    for (int i = 0; i < depth; ++i) s += "{\"a\":";
    s += "1";
    for (int i = 0; i < depth; ++i) s += "}";
    return s;
}

} // namespace

int main() {
    using namespace zynta;

    // The limit itself is 512 nested containers.
    const int kLimit = 512;

    // A document at the limit parses.
    {
        auto v = json_parse(nested_array(kLimit));
        assert(v && v->kind == Value::Kind::Array);
    }

    // A document one level past the limit is rejected with an error that
    // names the limit.
    {
        bool threw = false;
        std::string message;
        try {
            json_parse(nested_array(kLimit + 1));
        } catch (const std::exception& e) {
            threw = true;
            message = e.what();
        }
        assert(threw);
        assert(message.find("nesting depth") != std::string::npos);
        assert(message.find("512") != std::string::npos);
    }

    // The old behaviour was a stack overflow: the process died. A document
    // far past the limit has to be rejected, not crash.
    {
        bool threw = false;
        try {
            json_parse(nested_array(200000));
        } catch (const std::exception& e) {
            threw = true;
        }
        assert(threw);
    }

    // Objects count towards the limit as well.
    {
        bool threw = false;
        try {
            json_parse(nested_object(kLimit + 1));
        } catch (const std::exception& e) {
            threw = true;
        }
        assert(threw);
    }

    // An empty container still counts as one level, so an empty array at
    // the limit is fine and one past it is not.
    {
        std::string s(kLimit, '[');
        s.append(kLimit, ']');
        auto v = json_parse(s);
        assert(v && v->kind == Value::Kind::Array);
    }

    // A rejected document does not leave the parser in a broken state: the
    // next document parses normally.
    {
        try {
            json_parse(nested_array(kLimit + 1));
        } catch (const std::exception& e) {
        }
        auto v = json_parse("{\"ok\":true}");
        assert(v && v->kind == Value::Kind::Dict);
        assert(json_as_int(json_as_object(v).at("ok")) == 1);
    }

    // A shallow document is unaffected.
    {
        auto v = json_parse("{\"a\":[1,2,{\"b\":[3]}]}");
        assert(v && v->kind == Value::Kind::Dict);
    }

    std::printf("json nesting depth tests ok\n");
    return 0;
}
