// =============================================================================
// zynta — malformed JSON request body regression tests
// =============================================================================
// A request that says its body is JSON but cannot be parsed is a malformed
// request, not an empty one. The server used to swallow the parse error and
// hand the handler a null body, so the request was answered with 200 and
// the client never learned that its body was broken.
//
// Covered:
//   * a malformed JSON body is answered with 400, not 200 with a null body
//   * the request is not dispatched to the handler at all
//   * the media type is matched the way it always was: the parameters of the
//     content type are ignored, and a "+json" suffix counts as JSON
//   * a body that is not claimed to be JSON is left alone (it is not the
//     server's job to guess)
//   * a valid JSON body is still parsed and still reaches the handler
// =============================================================================

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "zynta_http.h"

namespace {

// How many times the echo handler was called. A malformed body must never
// reach the handler, so the counter has to stay at zero for those requests.
std::atomic<int> g_echo_calls{0};

// A tiny raw-socket HTTP client: it writes the exact bytes it is given
// and reads whatever comes back.
class RawClient {
public:
    explicit RawClient(int port) {
        fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
        assert(fd_ >= 0);
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(static_cast<uint16_t>(port));
        addr.sin_addr.s_addr = inet_addr("127.0.0.1");
        assert(::connect(fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);
    }

    ~RawClient() {
        if (fd_ >= 0) ::close(fd_);
    }

    RawClient(const RawClient&) = delete;
    RawClient& operator=(const RawClient&) = delete;

    void send_raw(const std::string& bytes) {
        std::size_t sent = 0;
        while (sent < bytes.size()) {
            ssize_t n = ::send(fd_, bytes.data() + sent, bytes.size() - sent, 0);
            assert(n > 0);
            sent += static_cast<std::size_t>(n);
        }
    }

    std::string read_all(int timeout_ms = 5000) {
        std::string out;
        char buf[4096];
        const auto deadline =
            std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        for (;;) {
            const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
                                  deadline - std::chrono::steady_clock::now())
                                  .count();
            if (left <= 0) break;
            struct pollfd pfd{};
            pfd.fd = fd_;
            pfd.events = POLLIN;
            const int ready = ::poll(&pfd, 1, static_cast<int>(left));
            if (ready <= 0) break;
            ssize_t n = ::recv(fd_, buf, sizeof(buf), 0);
            if (n <= 0) break;
            out.append(buf, static_cast<std::size_t>(n));
        }
        return out;
    }

    std::string request(const std::string& bytes, int timeout_ms = 5000) {
        send_raw(bytes);
        return read_all(timeout_ms);
    }

private:
    int fd_ = -1;
};

// The status code of a response, or 0 when there is no status line.
int status_of(const std::string& response) {
    if (response.compare(0, 5, "HTTP/") != 0) return 0;
    std::size_t sp = response.find(' ');
    if (sp == std::string::npos) return 0;
    return std::atoi(response.c_str() + sp + 1);
}

// The body of a response: everything after the blank line.
std::string body_of(const std::string& response) {
    std::size_t sep = response.find("\r\n\r\n");
    if (sep == std::string::npos) return "";
    return response.substr(sep + 4);
}

// Start the server on an ephemeral port and wait until it is listening.
class TestServer {
public:
    explicit TestServer(std::size_t workers = 0) {
        server_ = std::make_shared<zynta::Server>(workers);
        server_->router().add("POST", "/echo", [](const zynta::Request& req) {
            g_echo_calls.fetch_add(1);
            if (req.json_body) return zynta::Response::json(200, "OK", req.json_body);
            return zynta::Response::json(200, "OK", zynta::Value::make_null());
        });

        std::shared_ptr<zynta::Server> srv = server_;
        thread_ = std::thread([srv] { srv->run("127.0.0.1", 0); });

        for (int i = 0; i < 200 && port() == 0; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        assert(port() != 0);
    }

    ~TestServer() {
        server_->stop();
        thread_.detach();
    }

    int port() const { return server_->bound_port(); }

private:
    std::shared_ptr<zynta::Server> server_;
    std::thread thread_;
};

// A POST request with the given content type and body.
std::string post_request(const std::string& content_type, const std::string& body) {
    std::string req = "POST /echo HTTP/1.1\r\n";
    req += "Host: 127.0.0.1\r\n";
    req += "Content-Type: " + content_type + "\r\n";
    req += "Content-Length: " + std::to_string(body.size()) + "\r\n";
    req += "\r\n";
    req += body;
    return req;
}

// A malformed body that claims to be JSON must be answered with 400 and
// must never reach the handler.
void assert_malformed_is_rejected(TestServer& srv, const std::string& content_type,
                                   const std::string& body,
                                   const std::string& what) {
    const int before = g_echo_calls.load();
    RawClient c(srv.port());
    const std::string res = c.request(post_request(content_type, body));

    if (status_of(res) != 400) {
        std::fprintf(stderr, "%s: expected 400, got %d (%s)\n", what.c_str(),
                     status_of(res), body_of(res).c_str());
        std::abort();
    }
    const std::string payload = body_of(res);
    if (payload.find("malformed JSON body") == std::string::npos) {
        std::fprintf(stderr, "%s: the 400 does not say what went wrong: %s\n",
                     what.c_str(), payload.c_str());
        std::abort();
    }
    if (g_echo_calls.load() != before) {
        std::fprintf(stderr, "%s: the malformed request reached the handler\n",
                     what.c_str());
        std::abort();
    }
}

void test_malformed_json_body_is_a_bad_request() {
    TestServer srv;
    assert_malformed_is_rejected(srv, "application/json",
                                 "{\"name\":\"alice\",\"age\":01}",
                                 "malformed number");
    assert_malformed_is_rejected(srv, "application/json", "{\"name\":",
                                 "truncated object");
    assert_malformed_is_rejected(srv, "application/json", "[1,2",
                                 "truncated array");
    assert_malformed_is_rejected(srv, "application/json", "{\"a\":1,}",
                                 "trailing comma");
    assert_malformed_is_rejected(srv, "application/json", "not json at all",
                                 "not json");
}

void test_malformed_json_body_is_rejected_for_every_json_media_type() {
    TestServer srv;
    assert_malformed_is_rejected(srv, "application/json; charset=utf-8",
                                 "{\"name\":", "content type with a parameter");
    assert_malformed_is_rejected(srv, "Application/JSON", "{\"name\":",
                                 "content type in a different case");
    assert_malformed_is_rejected(srv, "application/vnd.api+json", "{\"name\":",
                                 "json suffix media type");
}

void test_valid_json_body_still_reaches_the_handler() {
    TestServer srv;
    const int before = g_echo_calls.load();
    RawClient c(srv.port());
    const std::string body = "{\"name\":\"alice\",\"age\":30}";
    const std::string res = c.request(post_request("application/json", body));
    assert(status_of(res) == 200);
    // The body comes back parsed and re-serialized, so the fields are
    // compared one by one: the server does not have to echo the bytes
    // of the request, only the value they spell.
    const std::string echoed = body_of(res);
    assert(echoed.find("\"name\":\"alice\"") != std::string::npos);
    assert(echoed.find("\"age\":30") != std::string::npos);
    assert(g_echo_calls.load() == before + 1);
}

void test_a_body_that_is_not_claimed_to_be_json_is_left_alone() {
    TestServer srv;
    const int before = g_echo_calls.load();
    RawClient c(srv.port());
    const std::string res =
        c.request(post_request("text/plain", "this is not json"));
    // The server does not guess: a body that does not claim to be JSON is
    // not parsed, so the handler runs and sees no JSON body.
    assert(status_of(res) == 200);
    assert(body_of(res) == "null");
    assert(g_echo_calls.load() == before + 1);
}


// A body that carries bytes that are not valid UTF-8 must not make the
// error answer invalid UTF-8. The parser quotes the offending token in
// its message, and the answer is JSON text, which is UTF-8 (RFC 8259
// section 8.1): a client that decodes the answer as UTF-8 has to be
// able to read the error it was sent.
void test_the_error_answer_is_valid_utf8() {
    TestServer srv;
    // A body whose broken number token holds a byte that is not part of
    // any valid UTF-8 sequence. The parser quotes the token, so the
    // quoted byte ends up in the error message.
    const std::string body = std::string("{\"a\":") +
                              "\xff\xfe" + std::string(",\"b\":01}");
    RawClient c(srv.port());
    const std::string res = c.request(post_request("application/json", body));
    assert(status_of(res) == 400);
    const std::string payload = body_of(res);
    // The answer still says what is wrong with the body.
    assert(payload.find("malformed JSON body") != std::string::npos);
    // Every byte of the answer is part of a valid UTF-8 sequence.
    std::size_t i = 0;
    while (i < payload.size()) {
        const unsigned char c = static_cast<unsigned char>(payload[i]);
        std::size_t need = 0;
        if (c < 0x80) {
            need = 1;
        } else if (c >= 0xC2 && c <= 0xDF) {
            need = 2;
        } else if (c >= 0xE0 && c <= 0xEF) {
            need = 3;
        } else if (c >= 0xF0 && c <= 0xF4) {
            need = 4;
        } else {
            std::fprintf(stderr,
                         "the error answer is not valid UTF-8 at byte %zu: %s\n",
                         i, payload.c_str());
            std::abort();
        }
        if (i + need > payload.size()) {
            std::fprintf(stderr, "the error answer ends in the middle of a UTF-8 sequence\n");
            std::abort();
        }
        for (std::size_t k = 1; k < need; ++k) {
            const unsigned char cc = static_cast<unsigned char>(payload[i + k]);
            if (cc < 0x80 || cc > 0xBF) {
                std::fprintf(stderr,
                             "the error answer is not valid UTF-8 at byte %zu\n", i);
                std::abort();
            }
        }
        i += need;
    }
}

// A body that nests far deeper than the parser can follow must be
// answered with a 400, not crash the server. The parser is a recursive
// descent parser, so the nesting depth of the document is the recursion
// depth of the parser: a body with a few hundred thousand nested arrays
// exhausted the stack of the worker thread and took the whole process
// down. The server has to survive it and keep serving.
void test_a_deeply_nested_body_is_rejected_and_the_server_survives() {
    TestServer srv;
    const int before = g_echo_calls.load();

    std::string body;
    body.reserve(400001);
    body.append(200000, '[');
    body += "1";
    body.append(200000, ']');

    RawClient c(srv.port());
    const std::string res = c.request(post_request("application/json", body));
    assert(status_of(res) == 400);
    assert(body_of(res).find("malformed JSON body") != std::string::npos);
    assert(g_echo_calls.load() == before);

    // The server is still there and still answers.
    RawClient c2(srv.port());
    const std::string res2 =
        c2.request(post_request("application/json", "{\"name\":\"alice\"}"));
    assert(status_of(res2) == 200);
    assert(g_echo_calls.load() == before + 1);
}

}  // namespace

int main() {
    test_malformed_json_body_is_a_bad_request();
    test_malformed_json_body_is_rejected_for_every_json_media_type();
    test_valid_json_body_still_reaches_the_handler();
    test_a_body_that_is_not_claimed_to_be_json_is_left_alone();
    test_the_error_answer_is_valid_utf8();
    test_a_deeply_nested_body_is_rejected_and_the_server_survives();
    std::printf("test_http_json_body: OK\n");
    return 0;
}
