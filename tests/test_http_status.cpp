// =============================================================================
// zynta — HTTP status semantics regression tests
// =============================================================================
// These cover the two places where the server said the wrong thing about
// what happened:
//
//   * a request for a known path with a method that is not registered
//     used to be answered with 404, so a client could not tell "this
//     resource does not exist" from "you used the wrong verb". RFC 9110
//     §15.5.6 asks for 405 with an Allow header listing the methods the
//     target does support.
//   * the reason phrase on the status line used to be whatever the caller
//     happened to pass, so a 404 could be announced as "404 Created".
//     The phrase is the server's own description of the outcome and has
//     to match the code.
//
// The tests talk raw TCP so that the exact status line and headers are
// observed, not a client library's normalised view of them.
// =============================================================================

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cassert>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "zynta_http.h"

namespace {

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

    std::string request(const std::string& bytes, int timeout_ms = 5000) {
        std::size_t sent = 0;
        while (sent < bytes.size()) {
            ssize_t n = ::send(fd_, bytes.data() + sent, bytes.size() - sent, 0);
            assert(n > 0);
            sent += static_cast<std::size_t>(n);
        }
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

private:
    int fd_ = -1;
};

// The status code of a response, or 0 when there is no status line.
int status_of(const std::string& response) {
    if (response.compare(0, 5, "HTTP/") != 0) return 0;
    const std::size_t sp = response.find(' ');
    if (sp == std::string::npos) return 0;
    return std::atoi(response.c_str() + sp + 1);
}

// The reason phrase of a response: the text between the code and CRLF on
// the status line.
std::string reason_of(const std::string& response) {
    const std::size_t sp = response.find(' ');
    if (sp == std::string::npos) return "";
    const std::size_t sp2 = response.find(' ', sp + 1);
    if (sp2 == std::string::npos) return "";
    const std::size_t eol = response.find("\r\n", sp2);
    if (eol == std::string::npos) return "";
    return response.substr(sp2 + 1, eol - sp2 - 1);
}

// The value of a response header, matched case-insensitively.
std::string header_of(const std::string& response, const std::string& name) {
    const std::size_t head_end = response.find("\r\n\r\n");
    const std::string head =
        head_end == std::string::npos ? response : response.substr(0, head_end);
    std::size_t pos = head.find("\r\n");
    pos = pos == std::string::npos ? head.size() : pos + 2;
    while (pos < head.size()) {
        const std::size_t eol = head.find("\r\n", pos);
        const std::string line =
            head.substr(pos, eol == std::string::npos ? std::string::npos : eol - pos);
        const std::size_t colon = line.find(':');
        if (colon != std::string::npos) {
            std::string key = line.substr(0, colon);
            for (char& c : key) {
                if (c >= 'A' && c <= 'Z') c = char(c - 'A' + 'a');
            }
            std::string want = name;
            for (char& c : want) {
                if (c >= 'A' && c <= 'Z') c = char(c - 'A' + 'a');
            }
            if (key == want) {
                std::string value = line.substr(colon + 1);
                while (!value.empty() && (value.front() == ' ' || value.front() == '\t')) {
                    value.erase(value.begin());
                }
                return value;
            }
        }
        if (eol == std::string::npos) break;
        pos = eol + 2;
    }
    return "";
}

std::string body_of(const std::string& response) {
    const std::size_t sep = response.find("\r\n\r\n");
    if (sep == std::string::npos) return "";
    return response.substr(sep + 4);
}

class TestServer {
public:
    explicit TestServer(std::size_t workers = 0) {
        server_ = std::make_shared<zynta::Server>(workers);
        // A read-only route: a POST to it must be answered with 405 and
        // an Allow header that names GET.
        server_->router().add("GET", "/items", [](const zynta::Request&) {
            return zynta::Response::json(200, zynta::Value::make_dict({
                {"items", zynta::Value::make_array({})},
            }));
        });
        // A route that answers with a status code of its own. The reason
        // phrase has to follow the code.
        server_->router().add("GET", "/gone", [](const zynta::Request&) {
            return zynta::Response::json(404, zynta::Value::make_dict({
                {"error", zynta::Value::make_string("not here")},
            }));
        });
        // A route that answers with 201, whose phrase is "Created".
        server_->router().add("POST", "/created", [](const zynta::Request&) {
            return zynta::Response::json(201, zynta::Value::make_dict({
                {"id", zynta::Value::make_int(7)},
            }));
        });
        // A path that answers to two methods: the Allow header has to
        // list both of them.
        server_->router().add("GET", "/both", [](const zynta::Request&) {
            return zynta::Response::json(200, zynta::Value::make_string("get"));
        });
        server_->router().add("DELETE", "/both", [](const zynta::Request&) {
            return zynta::Response::json(200, zynta::Value::make_string("delete"));
        });
        // A handler that returns a status code that is not an HTTP status
        // code: the server must not put it on the wire.
        server_->router().add("GET", "/broken", [](const zynta::Request&) {
            zynta::Response r;
            r.status = 999;
            r.reason = "Whatever";
            r.headers["Content-Type"] = "application/json";
            r.body = "{\"ok\":true}";
            return r;
        });
        // A handler that builds a response and then changes its status
        // afterwards. The reason phrase on the wire has to follow the
        // status code that is finally sent, not the one the response was
        // built with.
        server_->router().add("GET", "/upgraded", [](const zynta::Request&) {
            zynta::Response r = zynta::Response::json(
                404, zynta::Value::make_dict({{"error", zynta::Value::make_string("gone")}}));
            r.status = 500;
            return r;
        });
        // A handler that answers with an interim (1xx) status code. RFC
        // 9110 §15 makes those interim only: a client waits for a final
        // response, so a 1xx status line as the whole answer leaves the
        // client hanging.
        server_->router().add("GET", "/interim", [](const zynta::Request&) {
            zynta::Response r;
            r.status = 100;
            r.headers["Content-Type"] = "application/json";
            r.body = "{\"ok\":true}";
            return r;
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

std::string simple_request(const std::string& method, const std::string& path) {
    return method + " " + path + " HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n";
}

void test_wrong_method_is_answered_with_405() {
    TestServer srv;
    RawClient c(srv.port());
    const std::string res = c.request(simple_request("POST", "/items"));
    // Before the fix this was a 404: the client could not tell a wrong
    // verb from a missing resource.
    assert(status_of(res) == 405);
    assert(reason_of(res) == "Method Not Allowed");
    assert(body_of(res).find("method not allowed") != std::string::npos);
}

void test_405_carries_an_allow_header() {
    TestServer srv;
    RawClient c(srv.port());
    const std::string res = c.request(simple_request("POST", "/items"));
    // RFC 9110 §15.5.6: a 405 has to name the methods that are allowed.
    // HEAD is one of them: the path answers a HEAD request with the
    // headers of its GET (RFC 9110 §9.3.2), so a client that reads the
    // Allow header has to be told that HEAD works here too.
    assert(header_of(res, "Allow") == "GET, HEAD");
}

void test_allow_header_lists_every_allowed_method() {
    TestServer srv;
    RawClient c(srv.port());
    const std::string res = c.request(simple_request("POST", "/both"));
    assert(status_of(res) == 405);
    const std::string allow = header_of(res, "Allow");
    // Exact match: a list with a stray or repeated entry ("GET,,DELETE",
    // "GET, GET") is malformed, and a substring check would not notice.
    // HEAD sits next to GET because the path answers HEAD with the GET
    // response, so HEAD is a supported method of the resource.
    assert(allow == "GET, HEAD, DELETE");
}

void test_unknown_path_is_still_404() {
    TestServer srv;
    RawClient c(srv.port());
    const std::string res = c.request(simple_request("GET", "/nowhere"));
    // A path nobody registered is a 404, and it carries no Allow header:
    // there is no method to allow.
    assert(status_of(res) == 404);
    assert(reason_of(res) == "Not Found");
    assert(header_of(res, "Allow").empty());
}

void test_reason_phrase_matches_the_status_code() {
    TestServer srv;
    RawClient c(srv.port());
    const std::string res = c.request(simple_request("GET", "/gone"));
    // Before the fix the reason phrase was whatever the caller passed, so
    // this answered "404 Created".
    assert(status_of(res) == 404);
    assert(reason_of(res) == "Not Found");
}

void test_created_reason_phrase() {
    TestServer srv;
    RawClient c(srv.port());
    const std::string res = c.request(simple_request("POST", "/created"));
    assert(status_of(res) == 201);
    assert(reason_of(res) == "Created");
}

void test_registered_method_still_works() {
    TestServer srv;
    RawClient c(srv.port());
    const std::string res = c.request(simple_request("GET", "/items"));
    assert(status_of(res) == 200);
    assert(reason_of(res) == "OK");
}

void test_invalid_status_code_is_not_sent() {
    TestServer srv;
    RawClient c(srv.port());
    const std::string res = c.request(simple_request("GET", "/broken"));
    // "HTTP/1.1 999 Whatever" is not a status line a client can read, so
    // the server answers 500 and names the bad code instead.
    assert(status_of(res) == 500);
    assert(reason_of(res) == "Internal Server Error");
    assert(body_of(res).find("999") != std::string::npos);
}

void test_reason_phrase_follows_a_status_changed_after_the_response_was_built() {
    TestServer srv;
    RawClient c(srv.port());
    const std::string res = c.request(simple_request("GET", "/upgraded"));
    // The handler built the response as a 404 and then changed the status
    // to 500. If the reason phrase were frozen when the response was
    // built, the wire would say "HTTP/1.1 500 Not Found".
    assert(status_of(res) == 500);
    assert(reason_of(res) == "Internal Server Error");
}

void test_interim_status_code_is_not_sent_as_the_final_response() {
    TestServer srv;
    RawClient c(srv.port());
    const std::string res = c.request(simple_request("GET", "/interim"));
    // A 1xx status code is interim, so it cannot be the whole answer:
    // the client would wait for a final response that never comes.
    assert(status_of(res) == 500);
    assert(reason_of(res) == "Internal Server Error");
    assert(body_of(res).find("100") != std::string::npos);
}

}  // namespace

int main() {
    test_wrong_method_is_answered_with_405();
    test_405_carries_an_allow_header();
    test_allow_header_lists_every_allowed_method();
    test_unknown_path_is_still_404();
    test_reason_phrase_matches_the_status_code();
    test_created_reason_phrase();
    test_registered_method_still_works();
    test_invalid_status_code_is_not_sent();
    test_reason_phrase_follows_a_status_changed_after_the_response_was_built();
    test_interim_status_code_is_not_sent_as_the_final_response();
    std::printf("http status tests ok\n");
    return 0;
}
