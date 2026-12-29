// =============================================================================
// zynta — HTTP HEAD support regression tests
// =============================================================================
// A HEAD request asks for the headers of a resource without its content
// (RFC 9110 §9.3.2). Before this change the server answered a HEAD
// request with 404 (the method was not registered) or, worse, with the
// full body of the GET response.
//
// The tests talk raw TCP so that the exact bytes on the wire are
// observed: a HEAD response that still carries content is a protocol
// error even when a lenient client would ignore it.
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

// The bytes after the header block: the content of the response.
std::string body_of(const std::string& response) {
    const std::size_t sep = response.find("\r\n\r\n");
    if (sep == std::string::npos) return "";
    return response.substr(sep + 4);
}

class TestServer {
public:
    // The timeouts can be shortened, so a test does not have to wait
    // for the defaults.
    explicit TestServer(std::size_t workers = 0, int recv_ms = 0) {
        server_ = std::make_shared<zynta::Server>(workers);
        if (recv_ms > 0) server_->set_timeouts(recv_ms, recv_ms, recv_ms * 4);
        server_->router().add("GET", "/items", [](const zynta::Request&) {
            return zynta::Response::json(200, zynta::Value::make_dict({
                {"items", zynta::Value::make_array({})},
            }));
        });
        server_->router().add("GET", "/text", [](const zynta::Request&) {
            zynta::Response r;
            r.status = 200;
            r.headers["Content-Type"] = "text/plain";
            r.body = "hello head";
            return r;
        });
        // A path that only answers POST: a HEAD request there is a wrong
        // method, not a missing resource.
        server_->router().add("POST", "/users", [](const zynta::Request&) {
            return zynta::Response::json(201, zynta::Value::make_dict({
                {"id", zynta::Value::make_int(1)},
            }));
        });
        // A path that answers GET and POST: a HEAD request has to be
        // answered by the GET handler, because HEAD is GET without the
        // content.
        server_->router().add("GET", "/both", [](const zynta::Request&) {
            return zynta::Response::json(200, zynta::Value::make_dict({
                {"via", zynta::Value::make_string("get")},
            }));
        });
        server_->router().add("POST", "/both", [](const zynta::Request&) {
            return zynta::Response::json(201, zynta::Value::make_dict({
                {"via", zynta::Value::make_string("post")},
            }));
        });
        // An explicitly registered HEAD route wins over the GET route of
        // the same path: the handler that was written for HEAD is the
        // one the server has to ask.
        server_->router().add("HEAD", "/explicit", [](const zynta::Request&) {
            zynta::Response r;
            r.status = 200;
            r.headers["Content-Type"] = "text/plain";
            r.body = "explicit head";
            return r;
        });
        server_->router().add("GET", "/explicit", [](const zynta::Request&) {
            zynta::Response r;
            r.status = 200;
            r.headers["Content-Type"] = "text/plain";
            r.body = "explicit get";
            return r;
        });
        // A handler that throws: the server answers 500 instead of
        // dropping the connection.
        server_->router().add("GET", "/boom", [](const zynta::Request&) -> zynta::Response {
            throw std::runtime_error("handler failed");
        });
        // A handler that branches on the method. RFC 9110 §9.3.2 asks
        // for "the same header fields in response to a HEAD request as
        // it would have sent if the request method had been GET", so
        // the handler has to be asked the way the GET asks it.
        server_->router().add("GET", "/method", [](const zynta::Request& req) {
            zynta::Response r;
            r.status = 200;
            r.headers["Content-Type"] = "text/plain";
            r.body = (req.method == "GET") ? "get answer" : "other answer";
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

// The headers of a response, without the content.
std::string head_of(const std::string& response) {
    const std::size_t sep = response.find("\r\n\r\n");
    if (sep == std::string::npos) return response;
    return response.substr(0, sep + 4);
}

void test_head_is_answered_with_the_headers_of_the_get_response() {
    TestServer srv;
    const std::string get = RawClient(srv.port()).request(simple_request("GET", "/items"));
    const std::string head = RawClient(srv.port()).request(simple_request("HEAD", "/items"));
    // Before the fix a HEAD request was answered with 404: the method
    // was not registered, so the client was told the resource does not
    // exist even though a GET on it works.
    assert(status_of(head) == 200);
    assert(status_of(head) == status_of(get));
    // The header fields have to be the ones the GET carries, including
    // the length of the content that was left out.
    assert(head_of(head) == head_of(get));
    assert(header_of(head, "Content-Type") == header_of(get, "Content-Type"));
    assert(header_of(head, "Content-Length") == header_of(get, "Content-Length"));
}

void test_head_response_carries_no_content() {
    TestServer srv;
    const std::string head = RawClient(srv.port()).request(simple_request("HEAD", "/items"));
    // "The server MUST NOT send content in the response to a HEAD
    // request" (RFC 9110 §9.3.2): not one byte after the header block.
    assert(body_of(head).empty());
    // The Content-Length still states how long the content would have
    // been, so a client can tell an empty resource from a truncated
    // answer.
    assert(!header_of(head, "Content-Length").empty());
}

void test_head_reports_the_length_of_the_text_body() {
    TestServer srv;
    const std::string head = RawClient(srv.port()).request(simple_request("HEAD", "/text"));
    assert(status_of(head) == 200);
    assert(header_of(head, "Content-Length") == "10");
    assert(body_of(head).empty());
}

void test_get_still_returns_the_content() {
    TestServer srv;
    const std::string get = RawClient(srv.port()).request(simple_request("GET", "/text"));
    // The HEAD support must not have broken the normal path.
    assert(status_of(get) == 200);
    assert(body_of(get) == "hello head");
}

void test_head_on_an_unknown_path_is_404_without_content() {
    TestServer srv;
    const std::string head = RawClient(srv.port()).request(simple_request("HEAD", "/nowhere"));
    // A path nobody registered is still a 404, and the error body is
    // left out like every other content.
    assert(status_of(head) == 404);
    assert(body_of(head).empty());
}

void test_head_on_a_path_without_get_is_405_with_allow() {
    TestServer srv;
    const std::string head = RawClient(srv.port()).request(simple_request("HEAD", "/users"));
    // The path exists, but only for POST: the client used the wrong
    // method, and RFC 9110 §15.5.6 asks for 405 with an Allow header.
    assert(status_of(head) == 405);
    assert(header_of(head, "Allow") == "POST");
    assert(body_of(head).empty());
}

void test_the_allow_header_names_head_for_a_path_that_answers_get() {
    TestServer srv;
    // RFC 9110 §15.5.6: the Allow header of a 405 has to name every
    // method the target resource supports. The path answers a HEAD
    // request with the headers of its GET (RFC 9110 §9.3.2), so HEAD
    // is a supported method even though no HEAD route was registered.
    const std::string res = RawClient(srv.port()).request(simple_request("POST", "/items"));
    assert(status_of(res) == 405);
    assert(header_of(res, "Allow") == "GET, HEAD");
}

void test_the_allow_header_names_head_next_to_get() {
    TestServer srv;
    // A path that answers more than one method: HEAD is listed next to
    // the GET it mirrors, the other methods keep their own order.
    const std::string res = RawClient(srv.port()).request(simple_request("DELETE", "/both"));
    assert(status_of(res) == 405);
    assert(header_of(res, "Allow") == "GET, HEAD, POST");
}

void test_head_is_answered_by_the_get_handler_of_the_path() {
    TestServer srv;
    const std::string get = RawClient(srv.port()).request(simple_request("GET", "/method"));
    const std::string head = RawClient(srv.port()).request(simple_request("HEAD", "/method"));
    // The handler branches on the method, so it can tell a HEAD request
    // from a GET one. RFC 9110 §9.3.2 wants the answer to the HEAD
    // request to carry the header fields the GET would have sent, so
    // the handler has to be asked the way the GET asks it.
    assert(status_of(head) == 200);
    assert(header_of(get, "Content-Length") == "10");
    assert(header_of(head, "Content-Length") == header_of(get, "Content-Length"));
    assert(head_of(head) == head_of(get));
    // The content is left out, but the headers are the ones the GET
    // carries.
    assert(body_of(head).empty());
}

void test_a_broken_head_request_is_answered_without_content() {
    TestServer srv;
    // A HEAD request without a Host header: the request is refused
    // (400), and the refusal carries no content either.
    const std::string res = RawClient(srv.port()).request(
        "HEAD /items HTTP/1.1\r\n\r\n");
    assert(status_of(res) == 400);
    assert(body_of(res).empty());
}

void test_a_method_that_only_looks_like_head_is_not_a_head_request() {
    TestServer srv;
    // "HEADX" is a different method, not a HEAD request: it gets the
    // normal 405 answer, content included.
    const std::string res = RawClient(srv.port()).request(
        "HEADX /items HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n");
    assert(status_of(res) == 405);
    assert(body_of(res).find("method not allowed") != std::string::npos);
}

void test_head_on_a_path_with_get_and_post_is_answered_by_get() {
    TestServer srv;
    const std::string head = RawClient(srv.port()).request(simple_request("HEAD", "/both"));
    // HEAD is GET without the content, so the GET handler answers it --
    // not the POST handler, which would report the wrong representation.
    assert(status_of(head) == 200);
    assert(header_of(head, "Content-Length") ==
           header_of(RawClient(srv.port()).request(simple_request("GET", "/both")),
                     "Content-Length"));
    assert(body_of(head).empty());
}

void test_an_explicit_head_route_wins_over_the_get_route() {
    TestServer srv;
    const std::string head = RawClient(srv.port()).request(simple_request("HEAD", "/explicit"));
    // The server answers a HEAD request with the handler that was
    // registered for HEAD when there is one: that handler is the one
    // that knows what a HEAD answer to this path looks like.
    assert(status_of(head) == 200);
    assert(header_of(head, "Content-Length") == "13");
    assert(body_of(head).empty());
}

void test_a_throwing_handler_answers_a_head_request_without_content() {
    TestServer srv;
    const std::string head = RawClient(srv.port()).request(simple_request("HEAD", "/boom"));
    // The handler throws, so the server answers 500 instead of dropping
    // the connection. A HEAD request still gets no content, not even in
    // the error answer.
    assert(status_of(head) == 500);
    assert(body_of(head).empty());
}

void test_head_with_a_request_body_is_still_answered_without_content() {
    TestServer srv;
    // A HEAD request that carries a body is unusual but legal: the
    // server reads the body and answers the same way.
    const std::string head = RawClient(srv.port()).request(
        "HEAD /text HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Length: 3\r\n\r\nabc");
    assert(status_of(head) == 200);
    assert(header_of(head, "Content-Length") == "10");
    assert(body_of(head).empty());
}

void test_a_partial_method_is_not_yet_a_head_request() {
    // A short read timeout, so the server gives up on the incomplete
    // request quickly.
    TestServer srv(0, 300);
    RawClient c(srv.port());
    // The client sends the first four bytes of a method and stops. The
    // server cannot know yet whether the method is "HEAD" or
    // "HEADX": the token is not finished, so the method is unknown.
    const std::string res = c.request("HEAD", 4000);
    // The answer is the timeout error, and it carries its content: the
    // request was not known to be a HEAD request, and a client that is
    // waiting for the bytes the Content-Length announces has to get
    // them or the connection has to end.
    assert(status_of(res) == 408);
    assert(!body_of(res).empty());
    assert(header_of(res, "Content-Length") ==
           std::to_string(body_of(res).size()));
}

}  // namespace

int main() {
    test_head_is_answered_with_the_headers_of_the_get_response();
    test_head_response_carries_no_content();
    test_head_reports_the_length_of_the_text_body();
    test_get_still_returns_the_content();
    test_head_on_an_unknown_path_is_404_without_content();
    test_head_on_a_path_without_get_is_405_with_allow();
    test_the_allow_header_names_head_for_a_path_that_answers_get();
    test_the_allow_header_names_head_next_to_get();
    test_head_is_answered_by_the_get_handler_of_the_path();
    test_a_broken_head_request_is_answered_without_content();
    test_a_method_that_only_looks_like_head_is_not_a_head_request();
    test_head_on_a_path_with_get_and_post_is_answered_by_get();
    test_an_explicit_head_route_wins_over_the_get_route();
    test_a_throwing_handler_answers_a_head_request_without_content();
    test_head_with_a_request_body_is_still_answered_without_content();
    test_a_partial_method_is_not_yet_a_head_request();
    std::printf("http head tests ok\n");
    return 0;
}
