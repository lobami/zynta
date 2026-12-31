// =============================================================================
// zynta — HTTP chunked transfer-coding regression tests
// =============================================================================
// A client that does not know the length of the body it sends frames it
// with the chunked transfer coding (RFC 9112 §7.1). Before this change the
// server answered every such request with 501 "Transfer-Encoding is not
// supported", so a request body that was streamed instead of announced
// never reached the handler.
//
// The tests talk raw TCP, because the chunked framing is exactly the thing
// that has to be observed on the wire: the chunk sizes, the CRLF that ends
// every chunk, the last chunk and the trailer section.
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

    // Send the bytes and close the write side, so the server sees the end
    // of the request instead of waiting for more of it.
    std::string request_and_half_close(const std::string& bytes,
                                       int timeout_ms = 5000) {
        std::string out;
        std::size_t sent = 0;
        while (sent < bytes.size()) {
            ssize_t n = ::send(fd_, bytes.data() + sent, bytes.size() - sent, 0);
            assert(n > 0);
            sent += static_cast<std::size_t>(n);
        }
        ::shutdown(fd_, SHUT_WR);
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

int status_of(const std::string& response) {
    if (response.compare(0, 5, "HTTP/") != 0) return 0;
    std::size_t sp = response.find(' ');
    if (sp == std::string::npos) return 0;
    return std::atoi(response.c_str() + sp + 1);
}

std::string body_of(const std::string& response) {
    std::size_t sep = response.find("\r\n\r\n");
    if (sep == std::string::npos) return "";
    return response.substr(sep + 4);
}

// The handler echoes the body it received, so the test can tell whether
// the chunked body was decoded and delivered.
class TestServer {
public:
    explicit TestServer(std::size_t workers = 0) {
        server_ = std::make_shared<zynta::Server>(workers);
        server_->router().add("POST", "/echo", [](const zynta::Request& req) {
            zynta::Response r;
            r.status = 200;
            r.reason = "OK";
            r.headers["Content-Type"] = "text/plain";
            r.body = req.body;
            return r;
        });
        server_->router().add("POST", "/json", [](const zynta::Request& req) {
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

// A request with the chunked framing and the given body bytes.
std::string chunked_request(const std::string& path, const std::string& body,
                            const std::string& extra_headers = "") {
    std::string req = "POST " + path + " HTTP/1.1\r\n";
    req += "Host: 127.0.0.1\r\n";
    req += "Transfer-Encoding: chunked\r\n";
    req += extra_headers;
    req += "\r\n";
    if (!body.empty()) {
        char size[32];
        std::snprintf(size, sizeof(size), "%zx\r\n", body.size());
        req += size;
        req += body;
        req += "\r\n";
    }
    req += "0\r\n\r\n";
    return req;
}

void test_a_chunked_body_reaches_the_handler() {
    TestServer srv;
    const std::string res =
        RawClient(srv.port()).request(chunked_request("/echo", "hello"));
    assert(status_of(res) == 200);
    assert(body_of(res) == "hello");
}

void test_several_chunks_are_joined() {
    TestServer srv;
    std::string req = "POST /echo HTTP/1.1\r\n";
    req += "Host: 127.0.0.1\r\n";
    req += "Transfer-Encoding: chunked\r\n";
    req += "\r\n";
    req += "5\r\nhello\r\n";
    req += "1\r\n \r\n";
    req += "5\r\nworld\r\n";
    req += "0\r\n\r\n";
    const std::string res = RawClient(srv.port()).request(req);
    assert(status_of(res) == 200);
    assert(body_of(res) == "hello world");
}

void test_an_empty_chunked_body_is_an_empty_body() {
    TestServer srv;
    std::string req = "POST /echo HTTP/1.1\r\n";
    req += "Host: 127.0.0.1\r\n";
    req += "Transfer-Encoding: chunked\r\n";
    req += "\r\n";
    req += "0\r\n\r\n";
    const std::string res = RawClient(srv.port()).request(req);
    assert(status_of(res) == 200);
    assert(body_of(res).empty());
}

void test_a_chunked_json_body_is_parsed() {
    TestServer srv;
    const std::string res = RawClient(srv.port()).request(
        chunked_request("/json", "{\"name\":\"alice\"}",
                        "Content-Type: application/json\r\n"));
    assert(status_of(res) == 200);
    assert(body_of(res).find("alice") != std::string::npos);
}

void test_a_chunk_extension_is_ignored() {
    // RFC 9112 §7.1.1: a chunk may carry extensions, which the recipient
    // has to ignore.
    TestServer srv;
    std::string req = "POST /echo HTTP/1.1\r\n";
    req += "Host: 127.0.0.1\r\n";
    req += "Transfer-Encoding: chunked\r\n";
    req += "\r\n";
    req += "5;name=value\r\nhello\r\n";
    req += "0\r\n\r\n";
    const std::string res = RawClient(srv.port()).request(req);
    assert(status_of(res) == 200);
    assert(body_of(res) == "hello");
}

void test_a_trailer_section_is_accepted() {
    // RFC 9112 §7.1.2: the last chunk may be followed by trailer fields.
    TestServer srv;
    std::string req = "POST /echo HTTP/1.1\r\n";
    req += "Host: 127.0.0.1\r\n";
    req += "Transfer-Encoding: chunked\r\n";
    req += "\r\n";
    req += "5\r\nhello\r\n";
    req += "0\r\n";
    req += "X-Checksum: 1234\r\n";
    req += "\r\n";
    const std::string res = RawClient(srv.port()).request(req);
    assert(status_of(res) == 200);
    assert(body_of(res) == "hello");
}

void test_a_framing_field_in_the_trailer_section_is_refused() {
    // RFC 9110 §6.5.1: a trailer field that decides how the message is
    // framed must not be sent in the trailer section.
    TestServer srv;
    std::string req = "POST /echo HTTP/1.1\r\n";
    req += "Host: 127.0.0.1\r\n";
    req += "Transfer-Encoding: chunked\r\n";
    req += "\r\n";
    req += "5\r\nhello\r\n";
    req += "0\r\n";
    req += "Content-Length: 5\r\n";
    req += "\r\n";
    const std::string res = RawClient(srv.port()).request(req);
    assert(status_of(res) == 400);
    assert(body_of(res).find("forbidden trailer field") != std::string::npos);
}

void test_a_malformed_chunk_size_is_refused() {
    TestServer srv;
    std::string req = "POST /echo HTTP/1.1\r\n";
    req += "Host: 127.0.0.1\r\n";
    req += "Transfer-Encoding: chunked\r\n";
    req += "\r\n";
    req += "nothex\r\nhello\r\n0\r\n\r\n";
    const std::string res = RawClient(srv.port()).request(req);
    assert(status_of(res) == 400);
    assert(body_of(res).find("malformed chunk size") != std::string::npos);
}

void test_a_chunk_that_is_not_ended_by_a_crlf_is_refused() {
    TestServer srv;
    std::string req = "POST /echo HTTP/1.1\r\n";
    req += "Host: 127.0.0.1\r\n";
    req += "Transfer-Encoding: chunked\r\n";
    req += "\r\n";
    req += "5\r\nhelloXX";
    req += "0\r\n\r\n";
    const std::string res = RawClient(srv.port()).request(req);
    assert(status_of(res) == 400);
    assert(body_of(res).find("malformed chunked body") != std::string::npos);
}

void test_a_truncated_chunked_body_is_refused() {
    // The client announces a chunk of five bytes and sends three of them,
    // then closes: the message is incomplete and must not be served.
    TestServer srv;
    std::string req = "POST /echo HTTP/1.1\r\n";
    req += "Host: 127.0.0.1\r\n";
    req += "Transfer-Encoding: chunked\r\n";
    req += "\r\n";
    req += "5\r\nhel";
    const std::string res = RawClient(srv.port()).request_and_half_close(req);
    assert(status_of(res) == 400);
    assert(body_of(res).find("truncated") != std::string::npos);
}

void test_chunked_with_content_length_is_refused() {
    // RFC 9112 §6.1: a request that carries both is a smuggling attempt.
    TestServer srv;
    std::string req = "POST /echo HTTP/1.1\r\n";
    req += "Host: 127.0.0.1\r\n";
    req += "Transfer-Encoding: chunked\r\n";
    req += "Content-Length: 5\r\n";
    req += "\r\n";
    req += "5\r\nhello\r\n0\r\n\r\n";
    const std::string res = RawClient(srv.port()).request(req);
    assert(status_of(res) == 400);
    assert(body_of(res).find("Transfer-Encoding with Content-Length") !=
           std::string::npos);
}

void test_chunked_applied_twice_is_refused() {
    // RFC 9112 §7.1: the chunked coding must not be applied more than once.
    TestServer srv;
    std::string req = "POST /echo HTTP/1.1\r\n";
    req += "Host: 127.0.0.1\r\n";
    req += "Transfer-Encoding: chunked, chunked\r\n";
    req += "\r\n";
    req += "5\r\nhello\r\n0\r\n\r\n";
    const std::string res = RawClient(srv.port()).request(req);
    assert(status_of(res) == 400);
}

void test_chunked_that_is_not_the_last_coding_is_refused() {
    // RFC 9112 §6.3: the chunked coding has to be the last one.
    TestServer srv;
    std::string req = "POST /echo HTTP/1.1\r\n";
    req += "Host: 127.0.0.1\r\n";
    req += "Transfer-Encoding: chunked, gzip\r\n";
    req += "\r\n";
    req += "5\r\nhello\r\n0\r\n\r\n";
    const std::string res = RawClient(srv.port()).request(req);
    assert(status_of(res) == 400);
}

void test_a_chunked_request_on_http_1_0_is_refused() {
    // RFC 9112 §7.1: the chunked coding is an HTTP/1.1 feature.
    TestServer srv;
    std::string req = "POST /echo HTTP/1.0\r\n";
    req += "Transfer-Encoding: chunked\r\n";
    req += "\r\n";
    req += "5\r\nhello\r\n0\r\n\r\n";
    const std::string res = RawClient(srv.port()).request(req);
    assert(status_of(res) == 400);
}

void test_a_large_chunked_body_is_delivered() {
    // A body that does not fit in one socket buffer has to arrive whole.
    TestServer srv;
    std::string payload(200000, 'x');
    const std::string res =
        RawClient(srv.port()).request(chunked_request("/echo", payload));
    assert(status_of(res) == 200);
    assert(body_of(res).size() == payload.size());
}

} // namespace

int main() {
    test_a_chunked_body_reaches_the_handler();
    test_several_chunks_are_joined();
    test_an_empty_chunked_body_is_an_empty_body();
    test_a_chunked_json_body_is_parsed();
    test_a_chunk_extension_is_ignored();
    test_a_trailer_section_is_accepted();
    test_a_framing_field_in_the_trailer_section_is_refused();
    test_a_malformed_chunk_size_is_refused();
    test_a_chunk_that_is_not_ended_by_a_crlf_is_refused();
    test_a_truncated_chunked_body_is_refused();
    test_chunked_with_content_length_is_refused();
    test_chunked_applied_twice_is_refused();
    test_chunked_that_is_not_the_last_coding_is_refused();
    test_a_chunked_request_on_http_1_0_is_refused();
    test_a_large_chunked_body_is_delivered();
    std::printf("http chunked tests ok\n");
    return 0;
}
