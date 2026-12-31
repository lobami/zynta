// =============================================================================
// zynta — HTTP request framing regression tests
// =============================================================================
// These exercise the *wire format* of the server, not its handlers: the
// defects they guard against are all in how the server reads a request off
// the socket. That is why this test talks raw TCP instead of using an HTTP
// client library — a client library would normalise the very things that
// used to break (header case, a malformed Content-Length, a truncated body).
//
// Covered:
//   * field names are matched case-insensitively (RFC 9110 §5.1)
//   * a malformed Content-Length is answered with 400, not a dropped
//     connection (RFC 9112 §6.3)
//   * a Content-Length larger than the body actually sent is answered with
//     400 instead of being silently padded (RFC 9112 §6.3)
//   * a Transfer-Encoding request with a coding the server does not
//     understand is answered with 501 (RFC 9112 §6.1)
//   * conflicting duplicate Content-Length headers are answered with 400
//   * an HTTP/1.1 request without a Host header is answered with 400
//   * a request head larger than the limit is answered with 431
//   * a body larger than the limit is answered with 413
// =============================================================================

#include <arpa/inet.h>
#ifdef __linux__
#include <dirent.h>
#endif
#include <poll.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cassert>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <stdexcept>
#include <vector>
#include <string>
#include <thread>

#include "zynta_http.h"

namespace {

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

    // Read until the peer closes the connection, or until the timeout
    // expires. The server always closes after a single response, so this
    // normally terminates at once; the timeout keeps a wedged server from
    // hanging the test suite.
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

    // Half-close the connection so the server sees EOF after the bytes
    // we sent, instead of waiting for a body that never arrives.
    void shutdown_write() { ::shutdown(fd_, SHUT_WR); }

    // Send the request and return the full response.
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
    // A worker count of 0 lets the server size its pool after the machine.
    explicit TestServer(std::size_t workers = 0) {
        server_ = std::make_shared<zynta::Server>(workers);
        // A handler that echoes back whatever JSON body it was given, so
        // the tests can tell "the body was parsed" from "the body was
        // dropped".
        server_->router().add("POST", "/echo", [](const zynta::Request& req) {
            if (req.json_body) return zynta::Response::json(200, "OK", req.json_body);
            return zynta::Response::json(200, "OK", zynta::Value::make_null());
        });
        server_->router().add("GET", "/health", [](const zynta::Request&) {
            return zynta::Response::json(200, "OK", zynta::Value::make_string("ok"));
        });
        // A handler that throws: the server must still answer the client
        // and must not leak the connection's file descriptor.
        server_->router().add("GET", "/boom", [](const zynta::Request&) -> zynta::Response {
            throw std::runtime_error("handler blew up");
        });
        // A handler that lies about the length of its body: the server
        // must state the real length anyway.
        server_->router().add("GET", "/badlen", [](const zynta::Request&) {
            zynta::Response r;
            r.status = 200;
            r.reason = "OK";
            r.headers["content-length"] = "9999";
            r.body = "hello";
            return r;
        });
        // Echoes back the value of a repeated request field.
        server_->router().add("GET", "/tag", [](const zynta::Request& req) {
            auto it = req.headers.find("x-tag");
            const std::string value =
                it == req.headers.end() ? std::string() : it->second;
            return zynta::Response::json(200, "OK", zynta::Value::make_string(value));
        });
        // A big body: used to fill the socket buffers of a client that
        // never reads its answer.
        server_->router().add("GET", "/big", [](const zynta::Request&) {
            zynta::Response r;
            r.status = 200;
            r.reason = "OK";
            r.headers["Content-Type"] = "application/octet-stream";
            r.body.assign(16 * 1024 * 1024, 'x');
            return r;
        });
        // A handler that is slower than the request deadline: its
        // answer must still reach the client.
        server_->router().add("GET", "/slow", [](const zynta::Request&) {
            std::this_thread::sleep_for(std::chrono::milliseconds(2500));
            return zynta::Response::json(200, "OK", zynta::Value::make_string("slow"));
        });
        // A response that must not carry a body.
        server_->router().add("GET", "/nocontent", [](const zynta::Request&) {
            zynta::Response r;
            r.status = 204;
            r.reason = "No Content";
            return r;
        });

        // The server keeps running until stop() is called, so the
        // thread must hold its own reference to it.
        std::shared_ptr<zynta::Server> srv = server_;
        thread_ = std::thread([srv] {
            srv->run("127.0.0.1", 0);
        });

        // Wait for the server to publish the port it was given.
        for (int i = 0; i < 200 && port() == 0; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        assert(port() != 0);
    }

    ~TestServer() {
        server_->stop();
        // The server thread is blocked in accept(); closing the socket from
        // another thread is not possible here, so detach and let the
        // process exit clean it up.
        thread_.detach();
    }

    int port() const { return server_->bound_port(); }

    void set_timeouts(int recv_ms, int send_ms, int deadline_ms) {
        server_->set_timeouts(recv_ms, send_ms, deadline_ms);
    }

    void set_write_deadline(int ms) { server_->set_write_deadline(ms); }

private:
    std::shared_ptr<zynta::Server> server_;
    std::thread thread_;
};

void test_lowercase_header_names_are_honoured() {
    TestServer srv;
    RawClient c(srv.port());
    const std::string body = "{\"name\":\"bob\"}";
    std::string req = "POST /echo HTTP/1.1\r\n";
    req += "host: 127.0.0.1\r\n";
    req += "content-type: application/json\r\n";
    req += "content-length: " + std::to_string(body.size()) + "\r\n";
    req += "\r\n";
    req += body;

    const std::string res = c.request(req);
    assert(status_of(res) == 200);
    // Before the fix the lowercase header names were not recognised, so the
    // body was never read and never parsed: the handler saw no JSON.
    assert(body_of(res) == body);
}

void test_uppercase_header_names_are_honoured() {
    TestServer srv;
    RawClient c(srv.port());
    const std::string body = "{\"name\":\"bob\"}";
    std::string req = "POST /echo HTTP/1.1\r\n";
    req += "HOST: 127.0.0.1\r\n";
    req += "CONTENT-TYPE: application/json\r\n";
    req += "CONTENT-LENGTH: " + std::to_string(body.size()) + "\r\n";
    req += "\r\n";
    req += body;

    const std::string res = c.request(req);
    assert(status_of(res) == 200);
    assert(body_of(res) == body);
}

void test_content_type_with_parameters_is_json() {
    TestServer srv;
    RawClient c(srv.port());
    const std::string body = "{\"name\":\"bob\"}";
    std::string req = "POST /echo HTTP/1.1\r\n";
    req += "Host: 127.0.0.1\r\n";
    req += "Content-Type: Application/JSON; charset=utf-8\r\n";
    req += "Content-Length: " + std::to_string(body.size()) + "\r\n";
    req += "\r\n";
    req += body;

    const std::string res = c.request(req);
    assert(status_of(res) == 200);
    assert(body_of(res) == body);
}

void test_malformed_content_length_is_rejected() {
    TestServer srv;
    RawClient c(srv.port());
    std::string req = "POST /echo HTTP/1.1\r\n";
    req += "Host: 127.0.0.1\r\n";
    req += "Content-Type: application/json\r\n";
    req += "Content-Length: abc\r\n";
    req += "\r\n";

    const std::string res = c.request(req);
    // Before the fix std::stoul threw, the worker swallowed the exception
    // and the client got an empty reply with the connection dropped.
    assert(status_of(res) == 400);
    assert(!res.empty());
}

void test_negative_content_length_is_rejected() {
    TestServer srv;
    RawClient c(srv.port());
    std::string req = "POST /echo HTTP/1.1\r\n";
    req += "Host: 127.0.0.1\r\n";
    req += "Content-Length: -5\r\n";
    req += "\r\n";

    const std::string res = c.request(req);
    assert(status_of(res) == 400);
}

void test_truncated_body_is_rejected() {
    TestServer srv;
    RawClient c(srv.port());
    const std::string body = "{\"name\":\"bob\"}";
    std::string req = "POST /echo HTTP/1.1\r\n";
    req += "Host: 127.0.0.1\r\n";
    req += "Content-Type: application/json\r\n";
    req += "Content-Length: " + std::to_string(body.size() + 100) + "\r\n";
    req += "\r\n";
    req += body;
    c.send_raw(req);
    // Close the write side so the server sees EOF instead of waiting
    // for the rest of the announced body.
    c.shutdown_write();

    const std::string res = c.read_all();
    // Before the fix the body was padded with NUL bytes up to the declared
    // length, the JSON parse failed, and the handler answered "null".
    assert(status_of(res) == 400);
}

void test_conflicting_content_length_is_rejected() {
    TestServer srv;
    RawClient c(srv.port());
    std::string req = "POST /echo HTTP/1.1\r\n";
    req += "Host: 127.0.0.1\r\n";
    req += "Content-Length: 5\r\n";
    req += "Content-Length: 6\r\n";
    req += "\r\n";
    req += "hello";

    const std::string res = c.request(req);
    assert(status_of(res) == 400);
}

void test_an_unknown_transfer_encoding_is_not_implemented() {
    // The chunked coding is understood (RFC 9112 §7.1), a coding the
    // server cannot decode is not (RFC 9112 §6.1).
    TestServer srv;
    RawClient c(srv.port());
    std::string req = "POST /echo HTTP/1.1\r\n";
    req += "Host: 127.0.0.1\r\n";
    req += "Transfer-Encoding: gzip\r\n";
    req += "\r\n";
    req += "5\r\nhello\r\n0\r\n\r\n";

    const std::string res = c.request(req);
    assert(status_of(res) == 501);
}

void test_missing_host_is_rejected() {
    TestServer srv;
    RawClient c(srv.port());
    std::string req = "GET /health HTTP/1.1\r\n";
    req += "Connection: close\r\n";
    req += "\r\n";

    const std::string res = c.request(req);
    assert(status_of(res) == 400);
}

void test_oversized_head_is_rejected() {
    TestServer srv;
    RawClient c(srv.port());
    std::string req = "GET /health HTTP/1.1\r\n";
    req += "Host: 127.0.0.1\r\n";
    req += "X-Filler: ";
    req.append(zynta::kMaxHeadBytes + 1024, 'a');
    req += "\r\n\r\n";

    const std::string res = c.request(req);
    assert(status_of(res) == 431);
}

void test_oversized_body_is_rejected() {
    TestServer srv;
    RawClient c(srv.port());
    std::string req = "POST /echo HTTP/1.1\r\n";
    req += "Host: 127.0.0.1\r\n";
    req += "Content-Type: application/json\r\n";
    req += "Content-Length: " + std::to_string(zynta::kMaxBodyBytes + 1) + "\r\n";
    req += "\r\n";

    const std::string res = c.request(req);
    assert(status_of(res) == 413);
}

// A handler that throws must not leave the client hanging and must
// not leak the socket: before the fix the worker swallowed the exception,
// the client got no answer at all and the descriptor stayed open.
void test_handler_exception_returns_500() {
    TestServer srv;
    RawClient c(srv.port());
    const std::string req = "GET /boom HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n";

    const std::string res = c.request(req);
    // read_all() only terminates because the server closed the connection.
    assert(status_of(res) == 500);
    assert(!res.empty());
}

// The number of file descriptors this process currently holds.
int open_fd_count() {
#ifdef __linux__
    DIR* dir = ::opendir("/proc/self/fd");
    if (!dir) return -1;
    int count = 0;
    while (::readdir(dir) != nullptr) ++count;
    ::closedir(dir);
    return count;
#else
    return -1;
#endif
}

// Repeated failing requests must not accumulate descriptors.
void test_failed_requests_do_not_leak_descriptors() {
    const int before = open_fd_count();
    if (before < 0) return;  // not measurable on this platform

    TestServer srv;
    for (int i = 0; i < 40; ++i) {
        RawClient c(srv.port());
        const std::string req = "GET /boom HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n";
        const std::string res = c.request(req);
        assert(status_of(res) == 500);
    }

    const int after = open_fd_count();
    assert(after >= 0);
    // A small slack for the listening socket and the client sockets that
    // are closed by their destructors right at the end of the loop.
    assert(after - before < 8);
}

// A NUL byte is not a token character: before the fix strchr() matched
// the terminating NUL of the token set, so the NUL slipped through.
void test_nul_byte_in_method_is_rejected() {
    TestServer srv;
    RawClient c(srv.port());
    // The NUL is part of the method: the string is built with an explicit
    // length, because a plain "..." literal would stop at the NUL.
    const std::string method("GE\0T", 4);
    std::string req = method + " /health HTTP/1.1\r\n";
    req += "Host: 127.0.0.1\r\n\r\n";

    const std::string res = c.request(req);
    assert(status_of(res) == 400);
}

void test_nul_byte_in_header_name_is_rejected() {
    TestServer srv;
    RawClient c(srv.port());
    // The NUL is part of the field name (explicit length, see above).
    const std::string name("Ho\0st", 5);
    std::string req = "GET /health HTTP/1.1\r\n";
    req += name + ": 127.0.0.1\r\n\r\n";

    const std::string res = c.request(req);
    assert(status_of(res) == 400);
}

// A request line has exactly three tokens (RFC 9112 §3).
void test_request_line_with_extra_token_is_rejected() {
    TestServer srv;
    RawClient c(srv.port());
    std::string req = "GET /health HTTP/1.1 extra\r\n";
    req += "Host: 127.0.0.1\r\n\r\n";

    const std::string res = c.request(req);
    assert(status_of(res) == 400);
}

void test_request_line_with_too_few_tokens_is_rejected() {
    TestServer srv;
    RawClient c(srv.port());
    std::string req = "GET /health\r\n";
    req += "Host: 127.0.0.1\r\n\r\n";

    const std::string res = c.request(req);
    assert(status_of(res) == 400);
}

// "HTTP/1.1x" is not a version this server can serve.
void test_unsupported_http_version_is_rejected() {
    TestServer srv;
    RawClient c(srv.port());
    std::string req = "GET /health HTTP/1.1x\r\n";
    req += "Host: 127.0.0.1\r\n\r\n";

    const std::string res = c.request(req);
    assert(status_of(res) == 505);
}

// HTTP/1.0 has no Host requirement (RFC 9112 §3.2).
void test_http_1_0_without_host_is_accepted() {
    TestServer srv;
    RawClient c(srv.port());
    const std::string req = "GET /health HTTP/1.0\r\n\r\n";

    const std::string res = c.request(req);
    assert(status_of(res) == 200);
    assert(body_of(res) == "\"ok\"");
}

// Count how often a (case-insensitive) substring appears in a string.
int count_occurrences(const std::string& haystack, const std::string& needle) {
    if (needle.empty()) return 0;
    std::string h = haystack;
    std::string n = needle;
    for (char& c : h) if (c >= 'A' && c <= 'Z') c = char(c - 'A' + 'a');
    for (char& c : n) if (c >= 'A' && c <= 'Z') c = char(c - 'A' + 'a');
    int count = 0;
    std::size_t pos = 0;
    while ((pos = h.find(n, pos)) != std::string::npos) {
        ++count;
        pos += n.size();
    }
    return count;
}

// The server states the real length of the body. A handler-supplied
// Content-Length must not be able to contradict it (the header map is
// case-insensitive, so even a lowercase key used to suppress it).
void test_response_content_length_is_always_correct() {
    TestServer srv;
    RawClient c(srv.port());
    const std::string res = c.request("GET /badlen HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n");
    assert(status_of(res) == 200);
    assert(body_of(res) == "hello");
    assert(count_occurrences(res, "content-length") == 1);
    assert(res.find("Content-Length: 5\r\n") != std::string::npos);
    assert(res.find("9999") == std::string::npos);
}

// Repeated fields are combined instead of silently losing one of them.
void test_repeated_field_values_are_combined() {
    TestServer srv;
    RawClient c(srv.port());
    std::string req = "GET /tag HTTP/1.1\r\n";
    req += "Host: 127.0.0.1\r\n";
    req += "X-Tag: one\r\n";
    req += "x-tag: two\r\n\r\n";

    const std::string res = c.request(req);
    assert(status_of(res) == 200);
    assert(body_of(res) == "\"one, two\"");
}

// A control character inside a field value must be rejected: it would
// let a peer inject a field of its own into the response.
void test_control_character_in_field_value_is_rejected() {
    TestServer srv;
    RawClient c(srv.port());
    std::string req = "GET /health HTTP/1.1\r\n";
    req += "Host: 127.0.0.1\r\n";
    req += "X-Bad: a\rb\r\n\r\n";

    const std::string res = c.request(req);
    assert(status_of(res) == 400);
}

// The Host field carries a host and an optional port, no spaces.
void test_host_with_a_space_is_rejected() {
    TestServer srv;
    RawClient c(srv.port());
    std::string req = "GET /health HTTP/1.1\r\n";
    req += "Host: a b\r\n\r\n";

    const std::string res = c.request(req);
    assert(status_of(res) == 400);
}

// A path that arrives as raw UTF-8 is not a framing error: the request
// line is well formed, the handler simply gets the bytes as they came.
void test_raw_utf8_target_is_accepted() {
    TestServer srv;
    RawClient c(srv.port());
    std::string req = "GET /caf\xc3\xa9 HTTP/1.1\r\n";
    req += "Host: 127.0.0.1\r\n\r\n";

    const std::string res = c.request(req);
    // 404 (no such route) is fine: what matters is that it is not a
    // framing error.
    assert(status_of(res) == 404);
}

// A client that stops in the middle of the request head gets a 408 and
// not a dropped connection.
void test_request_head_timeout_returns_408() {
    TestServer srv;
    srv.set_timeouts(300, 300, 2000);
    RawClient c(srv.port());
    // No end of head: the server waits for the rest of it.
    c.send_raw("GET /health HTTP/1.1\r\nHost: 127.0.0.1\r\n");

    const std::string res = c.read_all();
    assert(status_of(res) == 408);
}

// A client that asks for a big body and never reads the answer must not
// pin a worker thread and a descriptor for good: the write deadline
// releases both, so the server keeps serving everybody else.
void test_non_reading_client_does_not_wedge_the_server() {
    // A small pool: one stuck client per worker, so the server really is
    // out of workers while the writes are pending.
    TestServer srv(2);
    srv.set_timeouts(500, 500, 3000);
    // The write has its own budget; it is what releases these writes.
    srv.set_write_deadline(3000);

    const int clients = 2;
    std::vector<std::unique_ptr<RawClient>> stuck;
    for (int i = 0; i < clients; ++i) {
        stuck.push_back(std::unique_ptr<RawClient>(new RawClient(srv.port())));
        // The body does not fit into the socket buffers, so the server
        // cannot finish the write while this client does not read.
        stuck.back()->send_raw("GET /big HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n");
    }
    // Wait until the server has taken the connections in.
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    const int during = open_fd_count();

    // Past the write deadline the server has to give up on these writes
    // and release the connections.
    std::this_thread::sleep_for(std::chrono::milliseconds(5000));
    const int after = open_fd_count();
    if (during >= 0 && after >= 0) {
        // Every stuck connection took a descriptor on the server side;
        // they have to be gone now.
        assert(after < during);
    }

    RawClient c(srv.port());
    const std::string res = c.request("GET /health HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n");
    assert(status_of(res) == 200);
}

// A 204 response carries neither a body nor a Content-Length.
void test_no_content_response_has_no_body() {
    TestServer srv;
    RawClient c(srv.port());
    const std::string res = c.request("GET /nocontent HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n");
    assert(status_of(res) == 204);
    assert(res.find("Content-Length") == std::string::npos);
    assert(body_of(res).empty());
}

// A handler that is slower than the request deadline must still get
// its answer: the write has its own budget, which starts when the write
// begins. Before that, the client got an empty reply.
void test_slow_handler_still_gets_an_answer() {
    TestServer srv(2);
    srv.set_timeouts(500, 500, 1000);
    RawClient c(srv.port());
    const std::string res = c.request("GET /slow HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n", 15000);
    assert(status_of(res) == 200);
    assert(body_of(res) == "\"slow\"");
}

// The public header must stay source-compatible: `Server s = {};`
// compiled before this change and has to keep compiling.
void test_server_is_constructible_from_an_init_list() {
    zynta::Server s = {};
    (void)s;
}

void test_ordinary_request_still_works() {
    TestServer srv;
    RawClient c(srv.port());
    std::string req = "GET /health HTTP/1.1\r\n";
    req += "Host: 127.0.0.1\r\n";
    req += "\r\n";

    const std::string res = c.request(req);
    assert(status_of(res) == 200);
    assert(body_of(res) == "\"ok\"");
}

} // namespace

int main() {
    test_ordinary_request_still_works();
    test_lowercase_header_names_are_honoured();
    test_uppercase_header_names_are_honoured();
    test_content_type_with_parameters_is_json();
    test_malformed_content_length_is_rejected();
    test_negative_content_length_is_rejected();
    test_truncated_body_is_rejected();
    test_conflicting_content_length_is_rejected();
    test_an_unknown_transfer_encoding_is_not_implemented();
    test_missing_host_is_rejected();
    test_oversized_head_is_rejected();
    test_oversized_body_is_rejected();
    test_handler_exception_returns_500();
    test_failed_requests_do_not_leak_descriptors();
    test_nul_byte_in_method_is_rejected();
    test_nul_byte_in_header_name_is_rejected();
    test_request_line_with_extra_token_is_rejected();
    test_request_line_with_too_few_tokens_is_rejected();
    test_unsupported_http_version_is_rejected();
    test_http_1_0_without_host_is_accepted();
    test_response_content_length_is_always_correct();
    test_repeated_field_values_are_combined();
    test_control_character_in_field_value_is_rejected();
    test_host_with_a_space_is_rejected();
    test_raw_utf8_target_is_accepted();
    test_request_head_timeout_returns_408();
    test_non_reading_client_does_not_wedge_the_server();
    test_no_content_response_has_no_body();
    test_slow_handler_still_gets_an_answer();
    test_server_is_constructible_from_an_init_list();
    std::printf("http framing tests ok\n");
    return 0;
}
