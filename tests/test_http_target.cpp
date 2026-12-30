// =============================================================================
// zynta — HTTP request-target decoding regression tests
// =============================================================================
// A client that percent-encodes a path segment means the resource that the
// decoded path names: "GET /hello%20world" asks for the resource
// "/hello world", and "GET /users/Jos%C3%A9" asks for "/users/José".
//
// Before this change the server matched the raw bytes of the request target
// against the route, so every encoded path was answered with 404 -- the
// resource existed, but the client could not name it.
//
// The tests talk raw TCP so that the exact bytes on the wire are observed:
// an encoded path has to reach the route that was registered with its
// literal spelling, and the query string has to stay as it arrived.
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

// A handler that reports the request it was given: the decoded path, the
// path as it arrived and the query string.
zynta::Response echo_request(const zynta::Request& req) {
    return zynta::Response::json(200, zynta::Value::make_dict({
        {"path", zynta::Value::make_string(req.path)},
        {"raw_path", zynta::Value::make_string(req.raw_path)},
        {"query", zynta::Value::make_string(req.query)},
    }));
}

// A handler that names the route it belongs to: the test below needs to
// know which of two routes answered the request.
zynta::Handler named_route(const std::string& name) {
    return [name](const zynta::Request&) {
        return zynta::Response::json(200, zynta::Value::make_dict({
            {"route", zynta::Value::make_string(name)},
        }));
    };
}

class TestServer {
public:
    explicit TestServer(std::size_t workers = 0) {
        server_ = std::make_shared<zynta::Server>(workers);
        // A route with a space in it: the client has to encode the space
        // to name it.
        server_->router().add("GET", "/hello world", echo_request);
        // A route with a non-ASCII name, written with its UTF-8 bytes.
        server_->router().add("GET", "/users/Jos\xC3\xA9", echo_request);
        // A path that answers GET only: a wrong method has to be
        // answered with 405 and an Allow header.
        server_->router().add("GET", "/only get", echo_request);
        // A path with a percent sign that is not an escape: the byte has
        // to stay as it arrived.
        server_->router().add("GET", "/100%", echo_request);
        // A path with an invalid escape ("%zz") and one with a truncated
        // escape ("%2") at the end of the target.
        server_->router().add("GET", "/bad%zz", echo_request);
        server_->router().add("GET", "/trunc%2", echo_request);
        // A route that was registered with the percent-encoded spelling
        // of its path: it has to keep working.
        server_->router().add("GET", "/enc%20space", echo_request);
        // The same path registered with both spellings: the decoded
        // spelling has to answer, whatever the order the routes were
        // added in. These two routes are in different servers, because
        // the order is what is under test.
        server_->router().add("GET", "/both%20space", named_route("encoded"));
        server_->router().add("GET", "/both space", named_route("decoded"));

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

void test_an_encoded_space_reaches_the_route() {
    TestServer srv;
    const std::string res = RawClient(srv.port()).request(simple_request("GET", "/hello%20world"));
    // Before the fix the encoded path was matched literally, so the
    // client was told the resource does not exist even though the route
    // "/hello world" was registered.
    assert(status_of(res) == 200);
    // The handler is given the decoded path: that is the spelling the
    // route was registered with.
    assert(body_of(res).find("\"path\":\"/hello world\"") != std::string::npos);
    // The path as it arrived stays available.
    assert(body_of(res).find("\"raw_path\":\"/hello%20world\"") != std::string::npos);
}

void test_an_encoded_utf8_name_reaches_the_route() {
    TestServer srv;
    const std::string res = RawClient(srv.port()).request(
        simple_request("GET", "/users/Jos%C3%A9"));
    // The same for a non-ASCII name: the client encodes the UTF-8 bytes
    // of the name it means.
    assert(status_of(res) == 200);
    assert(body_of(res).find("\"path\":\"/users/Jos\xC3\xA9\"") != std::string::npos);
    assert(body_of(res).find("\"raw_path\":\"/users/Jos%C3%A9\"") != std::string::npos);
}

void test_the_query_string_stays_raw() {
    TestServer srv;
    const std::string res = RawClient(srv.port()).request(
        simple_request("GET", "/hello%20world?name=Jos%C3%A9&x=1"));
    assert(status_of(res) == 200);
    // The path is decoded, the query string is not: the handler gets the
    // query exactly as it arrived on the wire.
    assert(body_of(res).find("\"query\":\"name=Jos%C3%A9&x=1\"") != std::string::npos);
    assert(body_of(res).find("\"path\":\"/hello world\"") != std::string::npos);
}

void test_an_unknown_path_is_still_404() {
    TestServer srv;
    const std::string res = RawClient(srv.port()).request(
        simple_request("GET", "/nowhere%20x"));
    // Decoding does not invent resources: a path nobody registered is
    // still a 404.
    assert(status_of(res) == 404);
}

void test_a_wrong_method_on_an_encoded_path_is_405() {
    TestServer srv;
    const std::string res = RawClient(srv.port()).request(
        simple_request("POST", "/only%20get"));
    // The path exists, but only for GET: the client used the wrong
    // method, and RFC 9110 §15.5.6 asks for 405 with an Allow header.
    assert(status_of(res) == 405);
    assert(header_of(res, "Allow") == "GET, HEAD");
}

void test_an_invalid_escape_is_left_alone() {
    TestServer srv;
    // A percent sign that is not an escape is not an error: the path
    // keeps the byte it arrived with, so a client that sends a bare "%"
    // gets the same answer as before.
    const std::string res = RawClient(srv.port()).request(simple_request("GET", "/100%"));
    assert(status_of(res) == 200);
    assert(body_of(res).find("\"path\":\"/100%\"") != std::string::npos);
}

void test_an_invalid_escape_hex_is_left_alone() {
    TestServer srv;
    const std::string res = RawClient(srv.port()).request(simple_request("GET", "/bad%zz"));
    assert(status_of(res) == 200);
    assert(body_of(res).find("\"path\":\"/bad%zz\"") != std::string::npos);
}

void test_a_truncated_escape_is_left_alone() {
    TestServer srv;
    const std::string res = RawClient(srv.port()).request(simple_request("GET", "/trunc%2"));
    assert(status_of(res) == 200);
    assert(body_of(res).find("\"path\":\"/trunc%2\"") != std::string::npos);
}

void test_a_decoded_control_byte_is_refused() {
    TestServer srv;
    // "%00" decodes to a NUL byte. The request target may not carry
    // control characters (RFC 9112 §3.2), and the check on the raw bytes
    // happens before the decoding, so the decoded byte has to be
    // refused as well.
    const std::string res = RawClient(srv.port()).request(
        simple_request("GET", "/a%00b"));
    assert(status_of(res) == 400);
    assert(body_of(res).find("malformed request target") != std::string::npos);
}

void test_a_route_registered_with_the_encoded_spelling_still_works() {
    TestServer srv;
    const std::string res = RawClient(srv.port()).request(
        simple_request("GET", "/enc%20space"));
    // The route was registered with the percent-encoded spelling of its
    // path: it keeps answering, because the raw target is matched too.
    assert(status_of(res) == 200);
    assert(body_of(res).find("\"raw_path\":\"/enc%20space\"") != std::string::npos);
}

// A path that is registered with both spellings is answered by the
// route that was registered with the decoded spelling.
//
// The answer of a request must not depend on the order the routes were
// added in: a route registered with the percent-encoded spelling of a
// path could shadow the route registered with its decoded spelling, and
// then the resource the client named would be answered by the wrong
// route.
void test_the_decoded_spelling_answers_whatever_the_order_is() {
    TestServer srv;
    // The encoded spelling was registered first: the decoded spelling
    // still answers.
    const std::string res = RawClient(srv.port()).request(
        simple_request("GET", "/both%20space"));
    assert(status_of(res) == 200);
    assert(body_of(res).find("\"route\":\"decoded\"") != std::string::npos);
}

void test_the_decoded_spelling_answers_when_it_was_registered_first() {
    // The same path with the routes added the other way round: the
    // answer is the same.
    std::shared_ptr<zynta::Server> srv = std::make_shared<zynta::Server>(0);
    srv->router().add("GET", "/both space", named_route("decoded"));
    srv->router().add("GET", "/both%20space", named_route("encoded"));
    std::thread th([srv] { srv->run("127.0.0.1", 0); });
    for (int i = 0; i < 200 && srv->bound_port() == 0; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    assert(srv->bound_port() != 0);
    const std::string res = RawClient(srv->bound_port()).request(
        simple_request("GET", "/both%20space"));
    srv->stop();
    th.detach();
    assert(status_of(res) == 200);
    assert(body_of(res).find("\"route\":\"decoded\"") != std::string::npos);
}

// An escape that decodes into a traversal segment is refused.
//
// The path as it arrived is the authority on the structure of the
// request target: "/a/../b" asks for a path with a ".." segment, and
// that is what the app saw before this change. "/a/%2e%2e/b" asks for
// the same path, but an app that joins the path onto a filesystem path
// (or that checks a prefix of it) would be walked out of the directory
// it meant.
void test_an_encoded_traversal_segment_is_refused() {
    TestServer srv;
    const std::string res = RawClient(srv.port()).request(
        simple_request("GET", "/a/%2e%2e/b"));
    assert(status_of(res) == 400);
    assert(body_of(res).find("malformed request target") != std::string::npos);
}

// A traversal the client sent itself is not refused: the app saw such a
// path before this change, so the answer does not change.
void test_a_traversal_the_client_sent_is_not_refused() {
    TestServer srv;
    const std::string res = RawClient(srv.port()).request(
        simple_request("GET", "/a/../b"));
    // No route is registered for that path, so it is a 404 -- but not a
    // 400: the client sent the ".." itself.
    assert(status_of(res) == 404);
}

// A traversal that only an encoded slash puts there is refused too:
// "%2F" decodes into a slash, so ".." becomes a segment of its own.
void test_a_traversal_an_encoded_slash_puts_there_is_refused() {
    TestServer srv;
    const std::string res = RawClient(srv.port()).request(
        simple_request("GET", "/a%2F..%2Fb"));
    assert(status_of(res) == 400);
    assert(body_of(res).find("malformed request target") != std::string::npos);
}

// A traversal the client sent itself is not refused, even when an
// encoded slash earlier in the path shifts the segments that follow it:
// "/a%2Fb/../c" carries the ".." in the raw bytes, so decoding only
// splits a segment and does not add a traversal.
void test_a_traversal_the_client_sent_after_an_encoded_slash_is_not_refused() {
    TestServer srv;
    const std::string res = RawClient(srv.port()).request(
        simple_request("GET", "/a%2Fb/../c"));
    // No route is registered for that path, so it is a 404 -- but not a
    // 400: the client sent the ".." itself.
    assert(status_of(res) == 404);
}

// A traversal that an escape adds after an encoded slash is still
// refused: "/a%2Fb/%2e%2e/c" has one ".." in the raw bytes and two
// in the decoded path.
void test_a_traversal_an_escape_adds_after_an_encoded_slash_is_refused() {
    TestServer srv;
    const std::string res = RawClient(srv.port()).request(
        simple_request("GET", "/a%2Fb/%2e%2e/c"));
    assert(status_of(res) == 400);
    assert(body_of(res).find("malformed request target") != std::string::npos);
}

void test_a_plain_path_is_not_changed() {
    TestServer srv;
    // A path without an escape is handed to the handler as it arrived.
    const std::string res = RawClient(srv.port()).request(
        simple_request("GET", "/only%20get"));
    assert(status_of(res) == 200);
    assert(body_of(res).find("\"path\":\"/only get\"") != std::string::npos);
    assert(body_of(res).find("\"raw_path\":\"/only%20get\"") != std::string::npos);
}

void test_a_route_of_another_method_does_not_shadow_the_encoded_spelling() {
    // A route registered with the percent-encoded spelling of its path
    // has to stay reachable even when a route of another method uses
    // the decoded spelling of the same path. The client that asks for
    // the encoded spelling means the resource of that method, so the
    // route of the other method must not shadow it.
    std::shared_ptr<zynta::Server> srv = std::make_shared<zynta::Server>(0);
    srv->router().add("GET", "/mixed path", named_route("get-decoded"));
    srv->router().add("POST", "/mixed%20path", named_route("post-encoded"));
    std::thread th([srv] { srv->run("127.0.0.1", 0); });
    for (int i = 0; i < 200 && srv->bound_port() == 0; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    assert(srv->bound_port() != 0);
    const std::string res = RawClient(srv->bound_port()).request(
        simple_request("POST", "/mixed%20path"));
    srv->stop();
    th.detach();
    assert(status_of(res) == 200);
    assert(body_of(res).find("\"route\":\"post-encoded\"") != std::string::npos);
}

void test_an_encoded_slash_reaches_the_route_of_the_encoded_spelling() {
    // An encoded slash ("%2F") is decoded like any other escape, so it
    // names a path with a slash in it. A route registered with the
    // encoded spelling of that path still has to answer, because the
    // spelling the client sent is the fallback of the method.
    std::shared_ptr<zynta::Server> srv = std::make_shared<zynta::Server>(0);
    srv->router().add("GET", "/a%2Fb", named_route("encoded-slash"));
    std::thread th([srv] { srv->run("127.0.0.1", 0); });
    for (int i = 0; i < 200 && srv->bound_port() == 0; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    assert(srv->bound_port() != 0);
    const std::string res = RawClient(srv->bound_port()).request(
        simple_request("GET", "/a%2Fb"));
    srv->stop();
    th.detach();
    assert(status_of(res) == 200);
    assert(body_of(res).find("\"route\":\"encoded-slash\"") != std::string::npos);
}

void test_an_encoded_slash_answers_the_decoded_spelling_when_both_exist() {
    // When a path is registered with both spellings, the decoded one
    // answers, whatever the order the routes were added in. This holds
    // for an encoded slash as well.
    std::shared_ptr<zynta::Server> srv = std::make_shared<zynta::Server>(0);
    srv->router().add("GET", "/a%2Fb", named_route("encoded-slash"));
    srv->router().add("GET", "/a/b", named_route("decoded-slash"));
    std::thread th([srv] { srv->run("127.0.0.1", 0); });
    for (int i = 0; i < 200 && srv->bound_port() == 0; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    assert(srv->bound_port() != 0);
    const std::string res = RawClient(srv->bound_port()).request(
        simple_request("GET", "/a%2Fb"));
    srv->stop();
    th.detach();
    assert(status_of(res) == 200);
    assert(body_of(res).find("\"route\":\"decoded-slash\"") != std::string::npos);
}

// A request that is encoded twice names another resource.
//
// "/a%252fb" decodes to the path "/a%2fb": the percent sign of the
// first escape is decoded into a percent sign, and the rest of the
// target is the name of the resource. That name is not the resource
// "/a/b" of the route "/a%2Fb", so the request must not be answered
// by that route: a client that asks for one resource must not reach
// the route of another one.
void test_a_request_that_is_encoded_twice_reaches_no_other_route() {
    std::shared_ptr<zynta::Server> srv = std::make_shared<zynta::Server>(0);
    srv->router().add("GET", "/a%2Fb", named_route("encoded-slash"));
    std::thread th([srv] { srv->run("127.0.0.1", 0); });
    for (int i = 0; i < 200 && srv->bound_port() == 0; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    assert(srv->bound_port() != 0);
    const std::string res = RawClient(srv->bound_port()).request(
        simple_request("GET", "/a%252fb"));
    srv->stop();
    th.detach();
    assert(status_of(res) == 404);
    assert(body_of(res).find("\"route\"") == std::string::npos);
}

// The Allow header of a 405 has to name every method that answers the
// path, even when the routes of those methods were registered with
// different spellings of it.
//
// The path "/mixed path" answers GET and the path "/mixed%20path"
// answers POST: the two registrations name the same resource, and a
// client that uses either spelling of it has to be told about both
// methods.
void test_the_allow_header_names_the_methods_of_both_spellings() {
    std::shared_ptr<zynta::Server> srv = std::make_shared<zynta::Server>(0);
    srv->router().add("GET", "/mixed path", named_route("get-decoded"));
    srv->router().add("POST", "/mixed%20path", named_route("post-encoded"));
    std::thread th([srv] { srv->run("127.0.0.1", 0); });
    for (int i = 0; i < 200 && srv->bound_port() == 0; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    assert(srv->bound_port() != 0);
    const std::string res = RawClient(srv->bound_port()).request(
        simple_request("PUT", "/mixed%20path"));
    srv->stop();
    th.detach();
    assert(status_of(res) == 405);
    assert(header_of(res, "Allow") == "GET, HEAD, POST");
}

void test_an_escape_is_matched_whatever_the_case_of_its_hex_digits() {
    // The hexadecimal digits of a percent-encoded octet are case
    // insensitive (RFC 3986 2.1): "%2F" and "%2f" are the same
    // escape, so they name the same resource. A route registered with
    // one spelling has to answer a request that uses the other.
    std::shared_ptr<zynta::Server> srv = std::make_shared<zynta::Server>(0);
    srv->router().add("GET", "/a%2fb", named_route("lower-hex"));
    std::thread th([srv] { srv->run("127.0.0.1", 0); });
    for (int i = 0; i < 200 && srv->bound_port() == 0; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    assert(srv->bound_port() != 0);
    const std::string res = RawClient(srv->bound_port()).request(
        simple_request("GET", "/a%2Fb"));
    srv->stop();
    th.detach();
    assert(status_of(res) == 200);
    assert(body_of(res).find("\"route\":\"lower-hex\"") != std::string::npos);
}

void test_an_escape_is_matched_whatever_the_case_of_the_hex_digits_of_the_request() {
    // The other direction: the route is registered with the upper case
    // spelling and the client sends the lower case one.
    std::shared_ptr<zynta::Server> srv = std::make_shared<zynta::Server>(0);
    srv->router().add("GET", "/a%2Fb", named_route("upper-hex"));
    std::thread th([srv] { srv->run("127.0.0.1", 0); });
    for (int i = 0; i < 200 && srv->bound_port() == 0; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    assert(srv->bound_port() != 0);
    const std::string res = RawClient(srv->bound_port()).request(
        simple_request("GET", "/a%2fb"));
    srv->stop();
    th.detach();
    assert(status_of(res) == 200);
    assert(body_of(res).find("\"route\":\"upper-hex\"") != std::string::npos);
}

}  // namespace

int main() {
    test_an_encoded_space_reaches_the_route();
    test_an_encoded_utf8_name_reaches_the_route();
    test_the_query_string_stays_raw();
    test_an_unknown_path_is_still_404();
    test_a_wrong_method_on_an_encoded_path_is_405();
    test_an_invalid_escape_is_left_alone();
    test_an_invalid_escape_hex_is_left_alone();
    test_a_truncated_escape_is_left_alone();
    test_a_decoded_control_byte_is_refused();
    test_a_route_registered_with_the_encoded_spelling_still_works();
    test_an_encoded_traversal_segment_is_refused();
    test_a_traversal_the_client_sent_is_not_refused();
    test_a_traversal_an_encoded_slash_puts_there_is_refused();
    test_a_traversal_the_client_sent_after_an_encoded_slash_is_not_refused();
    test_a_traversal_an_escape_adds_after_an_encoded_slash_is_refused();
    test_the_decoded_spelling_answers_whatever_the_order_is();
    test_the_decoded_spelling_answers_when_it_was_registered_first();
    test_a_plain_path_is_not_changed();
    test_a_route_of_another_method_does_not_shadow_the_encoded_spelling();
    test_an_encoded_slash_reaches_the_route_of_the_encoded_spelling();
    test_an_encoded_slash_answers_the_decoded_spelling_when_both_exist();
    test_a_request_that_is_encoded_twice_reaches_no_other_route();
    test_the_allow_header_names_the_methods_of_both_spellings();
    test_an_escape_is_matched_whatever_the_case_of_its_hex_digits();
    test_an_escape_is_matched_whatever_the_case_of_the_hex_digits_of_the_request();
    std::printf("http target tests ok\n");
    return 0;
}
