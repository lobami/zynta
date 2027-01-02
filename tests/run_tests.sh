#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT"

# The compiler used for the C++ unit tests. It has to be the same one the
# Makefile uses for the build: GNU make predefines CXX (g++), so the
# Makefile's `CXX ?= clang++` never takes effect. Hardcoding clang++ here
# broke the suite on hosts that only ship g++ (and vice versa), so the
# effective compiler is queried from make and only used as a fallback.
if [[ -z "${CXX:-}" ]]; then
    CXX_BIN="$(make -s -f Makefile print-cxx 2>/dev/null || true)"
else
    CXX_BIN="$CXX"
fi
if [[ -z "$CXX_BIN" ]] || ! command -v "$CXX_BIN" >/dev/null 2>&1; then
    CXX_BIN=""
    for cand in g++ clang++ c++; do
        if command -v "$cand" >/dev/null 2>&1; then
            CXX_BIN="$cand"
            break
        fi
    done
fi
CXX_BIN="${CXX_BIN:-g++}"

# Export the resolved compiler so the build and the unit tests below are
# compiled by the very same toolchain. Without this, `make build` would use
# its own idea of CXX while the test binaries used $CXX_BIN, so the tests
# could exercise a different standard library than the one under test.
export CXX="$CXX_BIN"

# 1. Build everything
make build >/dev/null

# 1b. The CLI in the tree has to be one this host can run.
#
# The repository used to carry a prebuilt CLI, so a fresh checkout on a
# different machine got a binary that could not be executed there at all:
# `zynta help` died with "Exec format error" and `zynta dev` never
# started. The binary must not be tracked, and the build must always
# produce one the host can run.
if git -C "$ROOT" ls-files --error-unmatch bin/zynta >/dev/null 2>&1; then
    echo "bin/zynta is tracked in the repository; a binary built elsewhere" >&2
    echo "cannot be executed on every host" >&2
    exit 1
fi

cli_help="$("$ROOT/bin/zynta" help 2>&1)" || {
    echo "bin/zynta could not be executed on this host: $cli_help" >&2
    exit 1
}
if [[ "$cli_help" != *"zynta new"* ]]; then
    echo "bin/zynta help did not print the usage text: $cli_help" >&2
    exit 1
fi

# 2. Smoke test the C++ server (hello_cpp) with curl
./hello_cpp 127.0.0.1 8765 &
HTTP_PID=$!
trap "kill $HTTP_PID 2>/dev/null || true" EXIT

# Wait up to 3s for the server to bind
for i in 1 2 3 4 5 6; do
    if curl -s --max-time 1 http://127.0.0.1:8765/health >/dev/null 2>&1; then break; fi
    sleep 0.5
done

# GET /health
got="$(curl -s --max-time 2 http://127.0.0.1:8765/health)"
if [[ "$got" != *'"status":"ok"'* ]]; then
    echo "GET /health returned wrong body: $got" >&2
    exit 1
fi

# GET /
got="$(curl -s --max-time 2 http://127.0.0.1:8765/)"
if [[ "$got" != *'"hello":"zynta"'* ]]; then
    echo "GET / returned wrong body: $got" >&2
    exit 1
fi

# POST /echo with JSON
got="$(curl -s --max-time 2 -X POST -H 'Content-Type: application/json' \
    -d '{"name":"alice","age":30}' http://127.0.0.1:8765/echo)"
if [[ "$got" != *'"name":"alice"'* ]] || [[ "$got" != *'"age":30'* ]]; then
    echo "POST /echo returned wrong body: $got" >&2
    exit 1
fi

# A malformed JSON number must not be accepted silently: "01" is not a valid
# RFC 8259 number, so the body parser rejects it.
# A body that claims to be JSON but cannot be parsed is a malformed request,
# so the server answers 400 and says what is wrong with the body. It used to
# swallow the parse error and answer 200 with a null body, so the client
# never learned that its body was broken.
code="$(curl -s --max-time 2 -o /tmp/zynta_malformed_json.out -w '%{http_code}' \
    -X POST -H 'Content-Type: application/json' \
    -d '{"name":"alice","age":01}' http://127.0.0.1:8765/echo)"
got="$(cat /tmp/zynta_malformed_json.out)"
if [[ "$code" != "400" ]]; then
    echo "POST /echo with malformed number should be a 400, got $code: $got" >&2
    exit 1
fi
if [[ "$got" != *'malformed JSON body'* ]]; then
    echo "POST /echo with malformed number should say the body is malformed: $got" >&2
    exit 1
fi

# A body that spells a character outside the Basic Multilingual Plane with a
# surrogate pair has to come back as the exact UTF-8 bytes of that character.
# The parser used to encode the two halves on their own, so the answer held
# two invalid three byte sequences (ED A0 BD ED B8 80) instead of the four
# byte sequence F0 9F 98 80 that U+1F600 needs. The bytes that reached the
# client were not valid UTF-8 at all.
got="$(curl -s --max-time 2 -X POST -H 'Content-Type: application/json' \
    -d '{"name":"\ud83d\ude00"}' http://127.0.0.1:8765/echo)"
want='{"name":"'"$(printf '\xf0\x9f\x98\x80')"'"}'
if [[ "$got" != "$want" ]]; then
    echo "POST /echo with a surrogate pair returned wrong bytes: $got" >&2
    exit 1
fi

# HEAD /health: the headers of the GET response, without the content
# (RFC 9110 §9.3.2). A client that only wants the headers has to get
# the same status and the same length the GET would have reported.
head_code="$(curl -s --max-time 2 -o /dev/null -w '%{http_code}' -I http://127.0.0.1:8765/health)"
if [[ "$head_code" != "200" ]]; then
    echo "HEAD /health expected 200 got $head_code" >&2
    exit 1
fi
head_len="$(curl -s --max-time 2 -I http://127.0.0.1:8765/health \
    | grep -i '^content-length:' | tr -d '\r' | awk '{print $2}')"
if [[ -z "$head_len" ]]; then
    echo "HEAD /health did not report a content length" >&2
    exit 1
fi

# 404
got="$(curl -s --max-time 2 -o /dev/null -w '%{http_code}' http://127.0.0.1:8765/missing)"
if [[ "$got" != "404" ]]; then
    echo "GET /missing expected 404 got $got" >&2
    exit 1
fi

# 3. REST API example: GET /users, POST /users with JSON body
./rest_api 127.0.0.1 8766 &
API_PID=$!
trap "kill $HTTP_PID $API_PID 2>/dev/null || true" EXIT

for i in 1 2 3 4 5 6; do
    if curl -s --max-time 1 http://127.0.0.1:8766/users >/dev/null 2>&1; then break; fi
    sleep 0.5
done

got="$(curl -s --max-time 2 http://127.0.0.1:8766/users)"
if [[ "$got" != *'"id":1'* ]] || [[ "$got" != *'"alice"'* ]]; then
    echo "GET /users returned wrong body: $got" >&2
    exit 1
fi

got="$(curl -s --max-time 2 -X POST -H 'Content-Type: application/json' \
    -d '{"name":"carol","age":42}' http://127.0.0.1:8766/users)"
if [[ "$got" != *'201'* && "$got" != *'"name":"carol"'* ]]; then
    echo "POST /users returned wrong body: $got" >&2
    exit 1
fi

# 4. JSON unit tests (compile + run a small C++ test)
"$CXX_BIN" -std=c++17 -O2 -Iinclude tests/test_json.cpp src/zynta_json.o -o /tmp/zynta_test_json
/tmp/zynta_test_json

# 4b. JSON number-parsing regression tests (RFC 8259 number grammar)
"$CXX_BIN" -std=c++17 -O2 -Iinclude tests/test_json_numbers.cpp src/zynta_json.o -o /tmp/zynta_test_json_numbers
/tmp/zynta_test_json_numbers

# 4b2. JSON unicode-escape regression tests (UTF-16 surrogate pairs).
# A \\u escape spells a UTF-16 code unit, and a code point outside the
# Basic Multilingual Plane needs two of them. The parser used to encode
# every code unit on its own, so a pair came out as two invalid three byte
# sequences instead of the four byte sequence the code point needs.
"$CXX_BIN" -std=c++17 -O2 -Iinclude tests/test_json_unicode.cpp src/zynta_json.o -o /tmp/zynta_test_json_unicode
/tmp/zynta_test_json_unicode

# 4b3. JSON number-writer regression tests. A double has to be written as
#      the shortest number that reads back unchanged, and the spelling must
#      not depend on the locale of the process: a locale with a comma as the
#      decimal separator used to turn 1.5 into "1,5", which is not JSON at
#      all, and "%.17g" used to turn 0.1 into "0.10000000000000001".
"$CXX_BIN" -std=c++17 -O2 -Iinclude tests/test_json_double_writer.cpp src/zynta_json.o -o /tmp/zynta_test_json_double_writer
/tmp/zynta_test_json_double_writer

# 4b4. JSON nesting-depth regression tests. The parser is a recursive
# descent parser, so the nesting depth of a document is the recursion depth
# of the parser. Without a limit a document with a few hundred thousand
# nested arrays exhausted the stack and killed the process, so a client that
# could send such a document (a JSON request body) could take the server
# down.
"$CXX_BIN" -std=c++17 -O2 -Iinclude tests/test_json_depth.cpp src/zynta_json.o -o /tmp/zynta_test_json_depth
/tmp/zynta_test_json_depth

# 4c. The same number tests against the classic-locale fallback converter.
# On toolchains that provide the floating point std::from_chars overloads the
# fallback is never selected, so it would otherwise go untested. The source
# is compiled separately here (instead of reusing src/zynta_json.o) so the
# shared object used by the other binaries stays intact.
"$CXX_BIN" -std=c++17 -O2 -Iinclude -DZYNTA_JSON_FORCE_FALLBACK \
    tests/test_json_numbers.cpp src/zynta_json.cpp -o /tmp/zynta_test_json_numbers_fallback
/tmp/zynta_test_json_numbers_fallback

# 4c2. The number writer against the classic-locale fallback. On toolchains
#       that provide the floating point std::to_chars overloads the fallback
#       is never selected, so it would otherwise go untested.
"$CXX_BIN" -std=c++17 -O2 -Iinclude -DZYNTA_JSON_FORCE_FALLBACK \
    tests/test_json_double_writer.cpp src/zynta_json.cpp -o /tmp/zynta_test_json_double_writer_fallback
/tmp/zynta_test_json_double_writer_fallback

# 4d. HTTP request-framing regression tests. These talk raw TCP, so they
# exercise the wire format the server parses (header name case,
# Content-Length grammar, oversized head/body) rather than a normalised
# client request.
"$CXX_BIN" -std=c++17 -O2 -Iinclude tests/test_http_framing.cpp src/zynta_json.o -o /tmp/zynta_test_http_framing
/tmp/zynta_test_http_framing

# 4d2. HTTP status-semantics regression tests. A known path with the wrong
#     method has to be answered with 405 and an Allow header, and the
#     reason phrase has to match the status code.
"$CXX_BIN" -std=c++17 -O2 -Iinclude tests/test_http_status.cpp src/zynta_json.o -o /tmp/zynta_test_http_status
/tmp/zynta_test_http_status

# 4d3. HTTP HEAD support regression tests. A HEAD request has to be
#      answered with the headers of the GET response of the same path
#      and without its content (RFC 9110 §9.3.2).
"$CXX_BIN" -std=c++17 -O2 -Iinclude tests/test_http_head.cpp src/zynta_json.o -o /tmp/zynta_test_http_head
/tmp/zynta_test_http_head

# 4d4. HTTP request-target decoding regression tests. A percent-encoded
#      path has to reach the route that was registered with its literal
#      spelling, the query string has to stay raw, and an escape that
#      decodes to a control byte has to be refused.
"$CXX_BIN" -std=c++17 -O2 -Iinclude tests/test_http_target.cpp src/zynta_json.o -o /tmp/zynta_test_http_target
/tmp/zynta_test_http_target

# 4d5. Malformed JSON body regression tests. A body that claims to be JSON
#      but cannot be parsed is a malformed request: it has to be answered
#      with 400 and it must never reach the handler.
"$CXX_BIN" -std=c++17 -O2 -Iinclude tests/test_http_json_body.cpp src/zynta_json.o -o /tmp/zynta_test_http_json_body
/tmp/zynta_test_http_json_body

# 4d6. HTTP chunked transfer-coding regression tests. A body that is
#      framed with the chunked coding (RFC 9112 §7.1) has to be decoded
#      and delivered to the handler, and a malformed framing has to be
#      refused.
"$CXX_BIN" -std=c++17 -O2 -Iinclude tests/test_http_chunked.cpp src/zynta_json.o -o /tmp/zynta_test_http_chunked
/tmp/zynta_test_http_chunked

# 4e. Database binding tests. They cover the error contract of the DB
# layer: a failing statement must leave a readable error message instead
# of being reported as "no rows".
"$CXX_BIN" -std=c++17 -O2 -Iinclude $(pkg-config --cflags sqlite3 2>/dev/null) \
    tests/test_db_errors.cpp src/zynta_db.o $(pkg-config --libs sqlite3 2>/dev/null || echo -lsqlite3) \
    -o /tmp/zynta_test_db_errors
/tmp/zynta_test_db_errors

# 4f. zynta.toml reader tests. The project file is what tells the dev
#     server the address to bind to and the database to talk to, so a
#     malformed file must be rejected loudly instead of being ignored.
"$CXX_BIN" -std=c++17 -O2 -Iinclude tests/test_config.cpp -o /tmp/zynta_test_config
/tmp/zynta_test_config

# 4g. HTTP host-resolution regression tests. The server used to hand the
#     host to inet_pton(), which only understands numeric addresses: a
#     host name like "localhost" silently bound every interface.
"$CXX_BIN" -std=c++17 -O2 -Iinclude tests/test_http_host.cpp src/zynta_json.o -o /tmp/zynta_test_http_host
/tmp/zynta_test_http_host

# 5. No-vis stdlib smoke: dict literal works as the zynta body type
NOVIS="${NOVIS_DIR:-../novis}/novis"
if [[ -x "$NOVIS" ]]; then
    "$NOVIS" check examples/stdlib_demo.novis >/dev/null
    out="$("$NOVIS" run examples/stdlib_demo.novis)"
    if [[ "$out" != *'name: alice'* ]]; then
        echo "stdlib_demo output mismatch: $out" >&2
        exit 1
    fi
fi

# 6. The project file drives the dev server. `zynta dev` reads the
#    [server] section of zynta.toml and hands the address to the novis
#    runtime, which binds to it instead of the address written in the app
#    source. The flow is only meaningful with a real novis binary, so it
#    is skipped when the sibling novis checkout is not built.
if [[ -x "$NOVIS" ]]; then
    PROJECT_DIR="$(mktemp -d)"
    NOVIS_ABS="$(cd "$(dirname "$NOVIS")" && pwd)/$(basename "$NOVIS")"
    # The dev server runs in its own process group (setsid below); the
    # variables it needs have to be exported for that child shell.
    export PROJECT_DIR NOVIS_ABS ROOT
    DEV_PID=""
    # The cleanup trap has to kill the smoke-test servers as well: the
    # trap set here replaces the one that killed them, and `trap - EXIT`
    # at the end of the block removed it entirely - so hello_cpp and
    # rest_api survived the suite and kept their ports bound.
    trap 'if [[ -n "${DEV_PID:-}" ]]; then kill -- -$DEV_PID 2>/dev/null || true; fi; kill $HTTP_PID $API_PID 2>/dev/null || true; rm -rf "$PROJECT_DIR"' EXIT

    cat >"$PROJECT_DIR/app.zynta" <<'APP'
fn index(req: dict) -> dict:
    return {"ok": true}

app: int = zynta_app_new()
zynta_route(app, "GET", "/", index)
zynta_run(app, "127.0.0.1", 18920)
APP

    # 6a. The port from zynta.toml wins over the address in the source.
    cat >"$PROJECT_DIR/zynta.toml" <<'TOML'
[server]
host = "127.0.0.1"
port = 18921
TOML

    setsid bash -c 'cd "$PROJECT_DIR" && PATH="$(dirname "$NOVIS_ABS"):$PATH" "$ROOT/bin/zynta" dev' \
        >/tmp/zynta_dev_config.log 2>&1 &
    DEV_PID=$!
    for i in 1 2 3 4 5 6 7 8 9 10; do
        if curl -s --max-time 1 http://127.0.0.1:18921/ >/dev/null 2>&1; then break; fi
        sleep 0.5
    done
    # The || true keeps a failed request from ending the suite under
    # "set -e" before the message below can say what went wrong.
    got="$(curl -s --max-time 2 http://127.0.0.1:18921/ || true)"
    if [[ "$got" != *'"ok":true'* ]]; then
        echo "zynta dev did not serve on the zynta.toml port 18921: $got" >&2
        cat /tmp/zynta_dev_config.log >&2
        exit 1
    fi
    # A HEAD request against the app the dev server runs has to be
    # answered with the headers of the GET response and without its
    # content: the dev server is the novis runtime, and it serves the
    # app through the same HTTP server as the C++ one.
    head_code="$(curl -s --max-time 2 -o /dev/null -w '%{http_code}' -I http://127.0.0.1:18921/ || true)"
    if [[ "$head_code" != "200" ]]; then
        echo "HEAD / on the dev server expected 200 got $head_code" >&2
        cat /tmp/zynta_dev_config.log >&2
        exit 1
    fi
    head_len="$(curl -s --max-time 2 -I http://127.0.0.1:18921/ | grep -i '^content-length:' | tr -d '\r' | awk '{print $2}')"
    if [[ -z "$head_len" ]]; then
        echo "HEAD / on the dev server did not report a content length" >&2
        cat /tmp/zynta_dev_config.log >&2
        exit 1
    fi
    # The address in the source must not be served any more: the config
    # replaced it, it did not add a second listener.
    if curl -s --max-time 1 http://127.0.0.1:18920/ >/dev/null 2>&1; then
        echo "zynta dev still answers on the source default port 18920" >&2
        exit 1
    fi
    kill -- -$DEV_PID 2>/dev/null || kill $DEV_PID 2>/dev/null || true
    wait $DEV_PID 2>/dev/null || true

    # 6b. A malformed port is a loud error, not a silent fallback.
    cat >"$PROJECT_DIR/zynta.toml" <<'TOML'
[server]
port = eighty
TOML
    if ( cd "$PROJECT_DIR" && PATH="$(dirname "$NOVIS_ABS"):$PATH" "$ROOT/bin/zynta" dev ) \
        >/tmp/zynta_dev_bad_config.log 2>&1; then
        echo "zynta dev should refuse to start with a malformed port" >&2
        cat /tmp/zynta_dev_bad_config.log >&2
        exit 1
    fi
    if ! grep -q "server.port" /tmp/zynta_dev_bad_config.log; then
        echo "zynta dev did not report the malformed port:" >&2
        cat /tmp/zynta_dev_bad_config.log >&2
        exit 1
    fi

    # 6b2. A port too large to be a number is out of range, and the
    #      message says so: the user has to look at the value, not for a
    #      typo.
    cat >"$PROJECT_DIR/zynta.toml" <<'TOML'
[server]
port = 99999999999999999999
TOML
    if ( cd "$PROJECT_DIR" && PATH="$(dirname "$NOVIS_ABS"):$PATH" "$ROOT/bin/zynta" dev ) \
        >/tmp/zynta_dev_range_config.log 2>&1; then
        echo "zynta dev should refuse to start with a port out of range" >&2
        cat /tmp/zynta_dev_range_config.log >&2
        exit 1
    fi
    if ! grep -q "65535" /tmp/zynta_dev_range_config.log; then
        echo "zynta dev did not report the valid port range:" >&2
        cat /tmp/zynta_dev_range_config.log >&2
        exit 1
    fi

    # 6b3. A section header the reader does not support is a loud error.
    #      Treating it as an unknown section would drop every setting
    #      under it, and the server would bind an address the file never
    #      asked for. Both an array of tables and a header with a stray
    #      bracket are checked: the second one is only caught when the
    #      whole header is validated, not just its first and last
    #      character.
    for header in '[[server]]' '[server]]'; do
        printf '%s\nport = 18921\n' "$header" >"$PROJECT_DIR/zynta.toml"
        if ( cd "$PROJECT_DIR" && PATH="$(dirname "$NOVIS_ABS"):$PATH" "$ROOT/bin/zynta" dev ) \
            >/tmp/zynta_dev_array_config.log 2>&1; then
            echo "zynta dev should refuse to start with the section header '$header'" >&2
            cat /tmp/zynta_dev_array_config.log >&2
            exit 1
        fi
        if ! grep -q "malformed section header" /tmp/zynta_dev_array_config.log; then
            echo "zynta dev did not report the malformed section header '$header':" >&2
            cat /tmp/zynta_dev_array_config.log >&2
            exit 1
        fi
    done

    # 6b4. The same key twice is a mistake, not a silent override.
    cat >"$PROJECT_DIR/zynta.toml" <<'TOML'
[server]
port = 18921
port = 18922
TOML
    if ( cd "$PROJECT_DIR" && PATH="$(dirname "$NOVIS_ABS"):$PATH" "$ROOT/bin/zynta" dev ) \
        >/tmp/zynta_dev_dup_config.log 2>&1; then
        echo "zynta dev should refuse to start with a duplicated key" >&2
        cat /tmp/zynta_dev_dup_config.log >&2
        exit 1
    fi
    if ! grep -q "duplicate key" /tmp/zynta_dev_dup_config.log; then
        echo "zynta dev did not report the duplicated key:" >&2
        cat /tmp/zynta_dev_dup_config.log >&2
        exit 1
    fi

    # 6c. A zynta.toml that is not a regular file is a loud error. It
    #     used to be read as an empty file, and an empty file is a valid
    #     project file with no settings - so the server started on the
    #     app's own address instead of the one the file asked for.
    rm -f "$PROJECT_DIR/zynta.toml"
    mkdir -p "$PROJECT_DIR/zynta.toml"
    if ( cd "$PROJECT_DIR" && PATH="$(dirname "$NOVIS_ABS"):$PATH" "$ROOT/bin/zynta" dev ) \
        >/tmp/zynta_dev_dir_config.log 2>&1; then
        echo "zynta dev should refuse to start with a directory named zynta.toml" >&2
        cat /tmp/zynta_dev_dir_config.log >&2
        exit 1
    fi
    if ! grep -q "not a regular file" /tmp/zynta_dev_dir_config.log; then
        echo "zynta dev did not report that zynta.toml is not a regular file:" >&2
        cat /tmp/zynta_dev_dir_config.log >&2
        exit 1
    fi
    rm -rf "$PROJECT_DIR/zynta.toml"

    # 6d. Every setting of the project file reaches the child, not
    #      only the port. A stand-in for the novis binary prints the
    #      environment it was started with, so the three variables are
    #      checked directly instead of through the address the server
    #      happens to bind. The stand-in is found first on the PATH, so
    #      the real binary is not started.
    mkdir -p "$PROJECT_DIR/shim"
    cat >"$PROJECT_DIR/shim/novis" <<'SHIM'
#!/bin/sh
echo "ZYNTA_HOST=$ZYNTA_HOST"
echo "ZYNTA_PORT=$ZYNTA_PORT"
echo "ZYNTA_DB_URL=$ZYNTA_DB_URL"
SHIM
    chmod +x "$PROJECT_DIR/shim/novis"
    cat >"$PROJECT_DIR/zynta.toml" <<'TOML'
[server]
host = "127.0.0.1"
port = 18921

[db]
url = "sqlite://./demo.db"
TOML
    shim_out="$( cd "$PROJECT_DIR" && PATH="$PROJECT_DIR/shim:$PATH" "$ROOT/bin/zynta" dev 2>&1 )" || true
    if ! grep -q "ZYNTA_HOST=127.0.0.1" <<<"$shim_out"; then
        echo "zynta dev did not hand the host from zynta.toml to the child:" >&2
        echo "$shim_out" >&2
        exit 1
    fi
    if ! grep -q "ZYNTA_PORT=18921" <<<"$shim_out"; then
        echo "zynta dev did not hand the port from zynta.toml to the child:" >&2
        echo "$shim_out" >&2
        exit 1
    fi
    if ! grep -q "ZYNTA_DB_URL=sqlite://./demo.db" <<<"$shim_out"; then
        echo "zynta dev did not hand the database url from zynta.toml to the child:" >&2
        echo "$shim_out" >&2
        exit 1
    fi

    # 6e. The host from the project file reaches the address the server
    #      binds, not only the port. The app source asks for 127.0.0.1 and
    #      the file asks for "localhost", so the two are told apart by the
    #      address the server reports.
    #      Unlike the earlier 127.0.0.2 case this one cannot check that
    #      the source address is not served: "localhost" and 127.0.0.1 are
    #      the same address. What is left of that check is covered by 6d
    #      (the host reaches the child) and 6f (the source address is
    #      served when there is no project file). The address the server
    #      really binds is pinned by tests/test_http_host.cpp.
    cat >"$PROJECT_DIR/zynta.toml" <<'TOML'
[server]
host = "localhost"
port = 18921
TOML
    setsid bash -c 'cd "$PROJECT_DIR" && PATH="$(dirname "$NOVIS_ABS"):$PATH" "$ROOT/bin/zynta" dev' \
        >/tmp/zynta_dev_host_config.log 2>&1 &
    DEV_PID=$!
    for i in 1 2 3 4 5 6 7 8 9 10; do
        if curl -s --max-time 1 http://127.0.0.1:18921/ >/dev/null 2>&1; then break; fi
        sleep 0.5
    done
    # The || true keeps a failed request from ending the suite under
    # "set -e" before the message below can say what went wrong.
    got="$(curl -s --max-time 2 http://127.0.0.1:18921/ || true)"
    if [[ "$got" != *'"ok":true'* ]]; then
        echo "zynta dev did not serve on the port from zynta.toml: $got" >&2
        cat /tmp/zynta_dev_host_config.log >&2
        exit 1
    fi
    if ! grep -q "serving on http://localhost:18921" /tmp/zynta_dev_host_config.log; then
        echo "zynta dev did not bind the host from zynta.toml:" >&2
        cat /tmp/zynta_dev_host_config.log >&2
        exit 1
    fi
    kill -- -$DEV_PID 2>/dev/null || kill $DEV_PID 2>/dev/null || true
    wait $DEV_PID 2>/dev/null || true

    # 6f. Without a project file the app keeps the address in its source.
    rm -f "$PROJECT_DIR/zynta.toml"
    setsid bash -c 'cd "$PROJECT_DIR" && PATH="$(dirname "$NOVIS_ABS"):$PATH" "$ROOT/bin/zynta" dev' \
        >/tmp/zynta_dev_no_config.log 2>&1 &
    DEV_PID=$!
    for i in 1 2 3 4 5 6 7 8 9 10; do
        if curl -s --max-time 1 http://127.0.0.1:18920/ >/dev/null 2>&1; then break; fi
        sleep 0.5
    done
    got="$(curl -s --max-time 2 http://127.0.0.1:18920/ || true)"
    if [[ "$got" != *'"ok":true'* ]]; then
        echo "zynta dev without a zynta.toml did not serve on 18920: $got" >&2
        cat /tmp/zynta_dev_no_config.log >&2
        exit 1
    fi
    kill -- -$DEV_PID 2>/dev/null || kill $DEV_PID 2>/dev/null || true
    wait $DEV_PID 2>/dev/null || true

    # 6g. The build command reports the exit code of the compiler it ran.
    #      A build that fails must not look like a success, so the raw
    #      wait status of the child is turned into the child's exit code.
    #      The stand-in has to be found before the real compiler, and the
    #      app.zynta written above has to stay in the project directory:
    #      without it the command stops with "no app.zynta in current
    #      directory" and exits 1, which is not the exit code under test.
    mkdir -p "$PROJECT_DIR/buildshim"
    cat >"$PROJECT_DIR/buildshim/novis" <<'SHIM'
#!/bin/sh
exit 3
SHIM
    chmod +x "$PROJECT_DIR/buildshim/novis"
    set +e
    ( cd "$PROJECT_DIR" && PATH="$PROJECT_DIR/buildshim:$PATH" "$ROOT/bin/zynta" build ) \
        >/tmp/zynta_build_fail.log 2>&1
    build_status=$?
    set -e
    if [[ "$build_status" != 3 ]]; then
        echo "zynta build did not report the exit code of the compiler (expected 3, got $build_status)" >&2
        cat /tmp/zynta_build_fail.log >&2
        exit 1
    fi

    # 6h. A build that succeeds produces the artifact where the command
    #      says it does, and says so. The stand-in below behaves like the
    #      compiler: it writes the binary the command asked for.
    mkdir -p "$PROJECT_DIR/buildshim_ok"
    cat >"$PROJECT_DIR/buildshim_ok/novis" <<'SHIM'
#!/bin/sh
# The last argument is the output path the build command asked for.
for last; do :; done
mkdir -p "$(dirname "$last")"
printf '#!/bin/sh\necho built-by-the-stand-in\n' >"$last"
chmod +x "$last"
SHIM
    chmod +x "$PROJECT_DIR/buildshim_ok/novis"
    rm -rf "$PROJECT_DIR/build"
    set +e
    ( cd "$PROJECT_DIR" && PATH="$PROJECT_DIR/buildshim_ok:$PATH" "$ROOT/bin/zynta" build ) \
        >/tmp/zynta_build_ok.log 2>&1
    build_status=$?
    set -e
    if [[ "$build_status" != 0 ]]; then
        echo "zynta build should succeed when the compiler produces the artifact (got $build_status)" >&2
        cat /tmp/zynta_build_ok.log >&2
        exit 1
    fi
    if [[ ! -x "$PROJECT_DIR/build/app" ]]; then
        echo "zynta build did not produce the artifact at build/app" >&2
        cat /tmp/zynta_build_ok.log >&2
        exit 1
    fi
    if ! grep -q "build/app" /tmp/zynta_build_ok.log; then
        echo "zynta build did not report the artifact it produced:" >&2
        cat /tmp/zynta_build_ok.log >&2
        exit 1
    fi

    # 6i. A compiler that reports success without producing the binary is
    #      not a successful build: the user would be left with a project
    #      that has no binary and no error to look at.
    mkdir -p "$PROJECT_DIR/buildshim_lie"
    cat >"$PROJECT_DIR/buildshim_lie/novis" <<'SHIM'
#!/bin/sh
exit 0
SHIM
    chmod +x "$PROJECT_DIR/buildshim_lie/novis"
    rm -rf "$PROJECT_DIR/build"
    # A binary from an earlier build is planted: the command must not
    # report success over an artifact it did not produce.
    mkdir -p "$PROJECT_DIR/build"
    printf '#!/bin/sh\necho stale\n' >"$PROJECT_DIR/build/app"
    chmod +x "$PROJECT_DIR/build/app"
    set +e
    ( cd "$PROJECT_DIR" && PATH="$PROJECT_DIR/buildshim_lie:$PATH" "$ROOT/bin/zynta" build ) \
        >/tmp/zynta_build_lie.log 2>&1
    build_status=$?
    set -e
    if [[ "$build_status" == 0 ]]; then
        echo "zynta build reported success although no artifact was produced" >&2
        cat /tmp/zynta_build_lie.log >&2
        exit 1
    fi
    if ! grep -q "build/app" /tmp/zynta_build_lie.log; then
        echo "zynta build did not say which artifact was missing:" >&2
        cat /tmp/zynta_build_lie.log >&2
        exit 1
    fi

    # 6k. The build directory belongs to the command: the user asked for a
    #      binary, not for a directory to create first. The stand-in below
    #      writes the artifact where it is told to and does NOT create the
    #      directory itself - so the build only succeeds when the command
    #      created ./build before it called the compiler.
    mkdir -p "$PROJECT_DIR/buildshim_nodir"
    cat >"$PROJECT_DIR/buildshim_nodir/novis" <<'SHIM'
#!/bin/sh
for last; do :; done
printf '#!/bin/sh\necho built-into-an-existing-directory\n' >"$last"
chmod +x "$last"
SHIM
    chmod +x "$PROJECT_DIR/buildshim_nodir/novis"
    rm -rf "$PROJECT_DIR/build"
    set +e
    ( cd "$PROJECT_DIR" && PATH="$PROJECT_DIR/buildshim_nodir:$PATH" "$ROOT/bin/zynta" build ) \
        >/tmp/zynta_build_nodir.log 2>&1
    build_status=$?
    set -e
    if [[ "$build_status" != 0 ]]; then
        echo "zynta build did not create the build directory itself (got $build_status)" >&2
        cat /tmp/zynta_build_nodir.log >&2
        exit 1
    fi
    if [[ ! -x "$PROJECT_DIR/build/app" ]]; then
        echo "zynta build did not produce the artifact in the directory it created" >&2
        cat /tmp/zynta_build_nodir.log >&2
        exit 1
    fi

    # 6l. A build that fails must not take the last working binary
    #      with it. The command moved the earlier artifact aside before
    #      building; when the build produces nothing, the earlier binary
    #      has to be back in place.
    rm -rf "$PROJECT_DIR/build"
    mkdir -p "$PROJECT_DIR/build"
    printf '#!/bin/sh\necho the-earlier-binary\n' >"$PROJECT_DIR/build/app"
    chmod +x "$PROJECT_DIR/build/app"
    set +e
    ( cd "$PROJECT_DIR" && PATH="$PROJECT_DIR/buildshim:$PATH" "$ROOT/bin/zynta" build ) \
        >/tmp/zynta_build_keep.log 2>&1
    build_status=$?
    set -e
    if [[ "$build_status" != 3 ]]; then
        echo "zynta build did not report the exit code of the compiler (expected 3, got $build_status)" >&2
        cat /tmp/zynta_build_keep.log >&2
        exit 1
    fi
    if [[ ! -x "$PROJECT_DIR/build/app" ]]; then
        echo "a failed build destroyed the binary of the previous build" >&2
        cat /tmp/zynta_build_keep.log >&2
        exit 1
    fi
    kept_out="$("$PROJECT_DIR/build/app")"
    if [[ "$kept_out" != "the-earlier-binary" ]]; then
        echo "the binary kept over a failed build does not run correctly: $kept_out" >&2
        exit 1
    fi
    if [[ -e "$PROJECT_DIR/build/.app.previous" ]]; then
        echo "a failed build left its backup of the previous artifact behind" >&2
        exit 1
    fi

    # 6m. An artifact the user cannot run is not the binary the command
    #      promised. The stand-in below writes a file that is not a
    #      program, and the command has to reject it.
    mkdir -p "$PROJECT_DIR/buildshim_noexec"
    cat >"$PROJECT_DIR/buildshim_noexec/novis" <<'SHIM'
#!/bin/sh
for last; do :; done
mkdir -p "$(dirname "$last")"
printf 'not a program\n' >"$last"
SHIM
    chmod +x "$PROJECT_DIR/buildshim_noexec/novis"
    rm -rf "$PROJECT_DIR/build"
    set +e
    ( cd "$PROJECT_DIR" && PATH="$PROJECT_DIR/buildshim_noexec:$PATH" "$ROOT/bin/zynta" build ) \
        >/tmp/zynta_build_noexec.log 2>&1
    build_status=$?
    set -e
    if [[ "$build_status" == 0 ]]; then
        echo "zynta build reported success although the artifact cannot be run" >&2
        cat /tmp/zynta_build_noexec.log >&2
        exit 1
    fi
    if ! grep -q "no executable at build/app" /tmp/zynta_build_noexec.log; then
        echo "zynta build did not say that the artifact is not a program:" >&2
        cat /tmp/zynta_build_noexec.log >&2
        exit 1
    fi
    if [[ -e "$PROJECT_DIR/build/app" ]]; then
        echo "zynta build left an artifact behind that cannot be run" >&2
        exit 1
    fi

    # 6j. The whole chain with the real compiler: `zynta build` asks the
    #      novis compiler for build/app, and the artifact has to be there
    #      afterwards and has to run. The stand-ins above prove what the
    #      command does with the compiler's answer; this case proves that
    #      the answer the real compiler gives is used - a command that
    #      dropped the -o would leave no artifact at all.
    #      The app written above uses the zynta builtins, which the
    #      native backend cannot compile, so a plain program is used
    #      here and the zynta app is put back afterwards.
    cp "$PROJECT_DIR/app.zynta" "$PROJECT_DIR/app.zynta.saved"
    cat >"$PROJECT_DIR/app.zynta" <<'APP'
print("built by the real compiler")
APP
    rm -rf "$PROJECT_DIR/build"
    set +e
    ( cd "$PROJECT_DIR" && PATH="$(dirname "$NOVIS_ABS"):$PATH" "$ROOT/bin/zynta" build ) \
        >/tmp/zynta_build_real.log 2>&1
    build_status=$?
    set -e
    if [[ "$build_status" != 0 ]]; then
        echo "zynta build failed with the real compiler (got $build_status)" >&2
        cat /tmp/zynta_build_real.log >&2
        mv "$PROJECT_DIR/app.zynta.saved" "$PROJECT_DIR/app.zynta"
        exit 1
    fi
    if [[ ! -x "$PROJECT_DIR/build/app" ]]; then
        echo "zynta build did not produce an executable at build/app" >&2
        cat /tmp/zynta_build_real.log >&2
        mv "$PROJECT_DIR/app.zynta.saved" "$PROJECT_DIR/app.zynta"
        exit 1
    fi
    real_out="$("$PROJECT_DIR/build/app")"
    if [[ "$real_out" != *"built by the real compiler"* ]]; then
        echo "the artifact produced by zynta build did not run as expected: $real_out" >&2
        mv "$PROJECT_DIR/app.zynta.saved" "$PROJECT_DIR/app.zynta"
        exit 1
    fi
    mv "$PROJECT_DIR/app.zynta.saved" "$PROJECT_DIR/app.zynta"
    rm -rf "$PROJECT_DIR"
    # Put the original cleanup back in place so the smoke-test servers are
    # still killed when the suite exits.
    trap "kill $HTTP_PID $API_PID 2>/dev/null || true" EXIT
fi

echo "zynta tests: ok"
