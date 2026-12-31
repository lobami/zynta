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

// The body of the final response of an exchange that carried an interim
// response: the interim response has a header block of its own, so the
// body follows the last header block.
std::string final_body_of(const std::string& response) {
    const std::size_t sep = response.rfind("\r\n\r\n");
    if (sep == std::string::npos) return "";
    return response.substr(sep + 4);
}

// The status of the final response of an exchange that carried an
// interim response: the interim response is a response of its own, so
// the status of the final one follows its last status line.
int final_status_of(const std::string& response) {
    const std::size_t last = response.rfind("HTTP/1.1 ");
    if (last == std::string::npos) return status_of(response);
    return std::atoi(response.c_str() + last + 9);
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

void test_a_100_continue_expectation_is_honoured_in_any_position() {
    // RFC 9110 §10.1.1: the Expect header carries a list of
    // expectations and the interim response is owed when the list holds
    // a 100-continue expectation, wherever it sits.
    TestServer srv;
    std::string req = "POST /echo HTTP/1.1\r\n";
    req += "Host: 127.0.0.1\r\n";
    req += "Transfer-Encoding: chunked\r\n";
    req += "Expect: something-else, 100-continue\r\n";
    req += "\r\n";
    req += "5\r\nhello\r\n";
    req += "0\r\n\r\n";
    const std::string res = RawClient(srv.port()).request(req);
    assert(res.find("100 Continue") != std::string::npos);
    assert(res.find("200 OK") != std::string::npos);
    assert(final_body_of(res) == "hello");
}

void test_an_http_1_0_client_gets_no_interim_response() {
    // RFC 9110 §15.2: a 1xx response must not be sent to an HTTP/1.0
    // client, and the expectation is ignored there (RFC 9110 §10.1.1).
    //
    // The body is framed with a length, so the server really is asked
    // for the interim response: a chunked body would be refused for
    // another reason (the chunked coding needs HTTP/1.1), and the
    // check below would pass on that error instead of on the answer
    // that matters.
    TestServer srv;
    std::string req = "POST /echo HTTP/1.0\r\n";
    req += "Content-Length: 5\r\n";
    req += "Expect: 100-continue\r\n";
    req += "\r\n";
    req += "hello";
    const std::string res = RawClient(srv.port()).request(req);
    assert(status_of(res) == 200);
    assert(res.find("100 Continue") == std::string::npos);
    assert(body_of(res) == "hello");
}

void test_an_unknown_expectation_is_refused() {
    // RFC 9110 §15.5.17: the answer to an expectation the server
    // cannot fulfil is 417. The server ignored such an expectation
    // before, so the client never learned that its request was not
    // going to be served the way it asked for.
    TestServer srv;
    std::string req = "POST /echo HTTP/1.1\r\n";
    req += "Host: 127.0.0.1\r\n";
    req += "Content-Length: 5\r\n";
    req += "Expect: something-else\r\n";
    req += "\r\n";
    req += "hello";
    const std::string res = RawClient(srv.port()).request(req);
    assert(status_of(res) == 417);
    assert(body_of(res).find("expectation cannot be fulfilled") !=
           std::string::npos);
    // The interim response is not owed here, so the answer is the
    // final one.
    assert(res.find("100 Continue") == std::string::npos);
}

void test_a_parameterised_100_continue_expectation_is_refused() {
    // The 100-continue expectation defines no parameter, so an
    // expectation that carries one is one the server cannot fulfil
    // (RFC 9110 §10.1.1).
    TestServer srv;
    std::string req = "POST /echo HTTP/1.1\r\n";
    req += "Host: 127.0.0.1\r\n";
    req += "Content-Length: 5\r\n";
    req += "Expect: 100-continue;foo\r\n";
    req += "\r\n";
    req += "hello";
    const std::string res = RawClient(srv.port()).request(req);
    assert(status_of(res) == 417);
    assert(body_of(res).find("expectation cannot be fulfilled") !=
           std::string::npos);
}

void test_an_empty_expectation_is_not_refused() {
    // A list may hold empty members (RFC 9110 §5.6.1), and a client
    // that asked for nothing is not asking for something the server
    // cannot fulfil. The request is served, and no interim response is
    // owed either.
    TestServer srv;
    std::string req = "POST /echo HTTP/1.1\r\n";
    req += "Host: 127.0.0.1\r\n";
    req += "Content-Length: 5\r\n";
    req += "Expect: \r\n";
    req += "\r\n";
    req += "hello";
    const std::string res = RawClient(srv.port()).request(req);
    assert(status_of(res) == 200);
    assert(res.find("100 Continue") == std::string::npos);
    assert(body_of(res) == "hello");
}

void test_an_empty_member_in_an_expectation_list_is_not_refused() {
    // The list "100-continue, ," holds a 100-continue expectation and
    // two empty members. The empty members are not expectations, so the
    // request is served with the interim response.
    TestServer srv;
    std::string req = "POST /echo HTTP/1.1\r\n";
    req += "Host: 127.0.0.1\r\n";
    req += "Content-Length: 5\r\n";
    req += "Expect: 100-continue, ,\r\n";
    req += "\r\n";
    req += "hello";
    const std::string res = RawClient(srv.port()).request(req);
    assert(res.find("100 Continue") != std::string::npos);
    assert(final_status_of(res) == 200);
    assert(final_body_of(res) == "hello");
}

void test_an_unknown_expectation_is_refused_before_the_body_is_read() {
    // The expectation is refused without reading the body: the client
    // does not have to send a body it will never be served for.
    TestServer srv;
    std::string req = "POST /echo HTTP/1.1\r\n";
    req += "Host: 127.0.0.1\r\n";
    req += "Transfer-Encoding: chunked\r\n";
    req += "Expect: something-else\r\n";
    req += "\r\n";
    const std::string res = RawClient(srv.port()).request(req);
    assert(status_of(res) == 417);
    assert(body_of(res).find("expectation cannot be fulfilled") !=
           std::string::npos);
}

void test_an_unknown_transfer_coding_is_refused() {
    // RFC 9112 §6.1: a transfer coding the server does not understand
    // is answered with 501.
    TestServer srv;
    std::string req = "POST /echo HTTP/1.1\r\n";
    req += "Host: 127.0.0.1\r\n";
    req += "Transfer-Encoding: gzip\r\n";
    req += "\r\n";
    const std::string res = RawClient(srv.port()).request(req);
    assert(status_of(res) == 501);
    assert(body_of(res).find("Transfer-Encoding is not supported") !=
           std::string::npos);
}

void test_an_unknown_coding_in_front_of_the_chunked_one_is_refused() {
    // RFC 9112 §6.1: the coding the server cannot decode sits in front
    // of the chunked one, so the body cannot be decoded at all.
    TestServer srv;
    std::string req = "POST /echo HTTP/1.1\r\n";
    req += "Host: 127.0.0.1\r\n";
    req += "Transfer-Encoding: gzip, chunked\r\n";
    req += "\r\n";
    req += "5\r\nhello\r\n";
    req += "0\r\n\r\n";
    const std::string res = RawClient(srv.port()).request(req);
    assert(status_of(res) == 501);
    assert(body_of(res).find("Transfer-Encoding is not supported") !=
           std::string::npos);
}

void test_duplicate_transfer_encoding_headers_are_refused() {
    // The two fields are combined into one list of codings
    // (RFC 9110 §5.3), so the chunked coding would be applied twice
    // (RFC 9112 §7.1). A client that sends the field twice must not
    // get a request that is framed differently from what it asked for.
    TestServer srv;
    std::string req = "POST /echo HTTP/1.1\r\n";
    req += "Host: 127.0.0.1\r\n";
    req += "Transfer-Encoding: chunked\r\n";
    req += "Transfer-Encoding: chunked\r\n";
    req += "\r\n";
    req += "5\r\nhello\r\n";
    req += "0\r\n\r\n";
    const std::string res = RawClient(srv.port()).request(req);
    assert(status_of(res) == 400);
}

void test_a_chunk_size_with_too_many_digits_is_refused() {
    // A chunk size that does not fit in 64 bits is a malformed size,
    // not a huge body: the size has to be refused instead of wrapping
    // around into a small number.
    TestServer srv;
    std::string req = "POST /echo HTTP/1.1\r\n";
    req += "Host: 127.0.0.1\r\n";
    req += "Transfer-Encoding: chunked\r\n";
    req += "\r\n";
    req += "FFFFFFFFFFFFFFFFF\r\n";
    const std::string res = RawClient(srv.port()).request(req);
    assert(status_of(res) == 400);
    assert(body_of(res).find("malformed chunk size") != std::string::npos);
}

void test_the_chunk_data_is_decoded_while_it_arrives() {
    // The data of a chunk is copied into the body as it arrives instead
    // of being collected in the read buffer first: a body near the
    // limit was resident twice that way, once as the raw bytes and
    // once as the decoded body.
    //
    // The decoder is driven directly here, so the bytes of the body can
    // be handed over one piece at a time. The first three bytes of a
    // five byte chunk have to be decoded before the decoder asks for
    // the rest of the chunk.
    std::string pending;
    std::string out;
    std::string detail;
    auto read_more = [&]() -> int {
        if (pending.empty()) {
            pending += "5\r\nhel";
            return 0;
        }
        // No more bytes are available.
        detail = "no more bytes";
        return 408;
    };
    const int status =
        zynta::Server::read_chunked_body(pending, out, read_more, detail);
    assert(status == 408);
    assert(out == "hel");
}

void test_the_decoder_decodes_a_body_that_arrives_in_one_piece() {
    std::string pending;
    std::string out;
    std::string detail;
    const std::string wire = "5\r\nhello\r\n0\r\n\r\n";
    std::size_t fed = 0;
    auto read_more = [&]() -> int {
        if (fed >= wire.size()) {
            detail = "no more bytes";
            return 408;
        }
        pending += wire.substr(fed);
        fed = wire.size();
        return 0;
    };
    const int status =
        zynta::Server::read_chunked_body(pending, out, read_more, detail);
    assert(status == 0);
    assert(out == "hello");
}

void test_a_body_that_arrives_in_many_chunks_is_decoded() {
    // A body that is streamed in many pieces has to arrive whole: the
    // decoder copies the pieces out of the read buffer as they come.
    TestServer srv;
    std::string req = "POST /echo HTTP/1.1\r\n";
    req += "Host: 127.0.0.1\r\n";
    req += "Transfer-Encoding: chunked\r\n";
    req += "\r\n";
    const std::string piece = "0123456789";
    std::string want;
    for (int i = 0; i < 500; ++i) {
        req += "a\r\n";
        req += piece;
        req += "\r\n";
        want += piece;
    }
    req += "0\r\n\r\n";
    const std::string res = RawClient(srv.port()).request(req);
    assert(status_of(res) == 200);
    assert(body_of(res) == want);
}

void test_a_whitespace_after_the_extension_semicolon_is_accepted() {
    // RFC 9112 §7.1.1: the chunk extension may be preceded by optional
    // whitespace.
    TestServer srv;
    std::string req = "POST /echo HTTP/1.1\r\n";
    req += "Host: 127.0.0.1\r\n";
    req += "Transfer-Encoding: chunked\r\n";
    req += "\r\n";
    req += "5; name=value\r\nhello\r\n";
    req += "0\r\n\r\n";
    const std::string res = RawClient(srv.port()).request(req);
    assert(status_of(res) == 200);
    assert(body_of(res) == "hello");
}

void test_a_quoted_extension_value_with_a_control_character_is_refused() {
    // RFC 9110 §5.6.4: the quoted string of a chunk extension carries no
    // control character.
    TestServer srv;
    std::string req = "POST /echo HTTP/1.1\r\n";
    req += "Host: 127.0.0.1\r\n";
    req += "Transfer-Encoding: chunked\r\n";
    req += "\r\n";
    req += "5;name=\"a\x01b\"\r\nhello\r\n";
    req += "0\r\n\r\n";
    const std::string res = RawClient(srv.port()).request(req);
    assert(status_of(res) == 400);
    assert(body_of(res).find("malformed chunk extension") != std::string::npos);
}

void test_a_trailer_field_that_is_not_forbidden_is_accepted() {
    // The forbidden list must not refuse a field that is allowed in the
    // trailer section.
    TestServer srv;
    std::string req = "POST /echo HTTP/1.1\r\n";
    req += "Host: 127.0.0.1\r\n";
    req += "Transfer-Encoding: chunked\r\n";
    req += "\r\n";
    req += "5\r\nhello\r\n";
    req += "0\r\n";
    req += "ETag: \"abc\"\r\n";
    req += "Accept-Ranges: bytes\r\n";
    req += "\r\n";
    const std::string res = RawClient(srv.port()).request(req);
    assert(status_of(res) == 200);
    assert(body_of(res) == "hello");
}

void test_a_malformed_chunk_extension_is_refused() {
    // RFC 9112 §7.1.1: the extension name is a token and its value
    // is a token or a quoted string. An empty value is malformed, and a
    // malformed extension is a malformed framing that is refused.
    TestServer srv;
    std::string req = "POST /echo HTTP/1.1\r\n";
    req += "Host: 127.0.0.1\r\n";
    req += "Transfer-Encoding: chunked\r\n";
    req += "\r\n";
    req += "5;name=\r\nhello\r\n";
    req += "0\r\n\r\n";
    const std::string res = RawClient(srv.port()).request(req);
    assert(status_of(res) == 400);
    assert(body_of(res).find("malformed chunk extension") != std::string::npos);
}

void test_a_quoted_chunk_extension_value_is_accepted() {
    // RFC 9112 §7.1.1: the value of an extension is a token or a
    // quoted string.
    TestServer srv;
    std::string req = "POST /echo HTTP/1.1\r\n";
    req += "Host: 127.0.0.1\r\n";
    req += "Transfer-Encoding: chunked\r\n";
    req += "\r\n";
    req += "5;name=\"a value\"\r\nhello\r\n";
    req += "0\r\n\r\n";
    const std::string res = RawClient(srv.port()).request(req);
    assert(status_of(res) == 200);
    assert(body_of(res) == "hello");
}

void test_every_forbidden_trailer_field_is_refused() {
    // A field that decides how the message is framed, is routed, is
    // authenticated or controls the response must not be sent in the
    // trailer section (RFC 9110 §6.5.1 and §16.3.2: such a field is not
    // allowable in a trailer by default).
    const char* const forbidden[] = {
        // Message framing.
        "Content-Length", "Transfer-Encoding", "Trailer", "TE",
        // Routing.
        "Host",
        // Request modifiers (controls and conditionals).
        "Cache-Control", "Expect", "Max-Forwards", "Pragma", "Range",
        // Authentication.
        "Authorization", "Cookie", "Proxy-Authenticate",
        "Proxy-Authorization",
        // Response control data.
        "Age", "Expires", "Retry-After", "Set-Cookie", "Vary", "Warning",
        // Payload processing.
        "Content-Encoding", "Content-Range", "Content-Type",
        // Connection control.
        "Connection", "Keep-Alive", "Proxy-Connection", "Upgrade", "Via",
    };
    for (const char* const field : forbidden) {
        TestServer srv;
        std::string req = "POST /echo HTTP/1.1\r\n";
        req += "Host: 127.0.0.1\r\n";
        req += "Transfer-Encoding: chunked\r\n";
        req += "\r\n";
        req += "5\r\nhello\r\n";
        req += "0\r\n";
        req += std::string(field) + ": 5\r\n";
        req += "\r\n";
        const std::string res = RawClient(srv.port()).request(req);
        assert(status_of(res) == 400);
        assert(body_of(res).find("forbidden trailer field") != std::string::npos);
    }
}

void test_a_trailer_value_with_a_control_character_is_refused() {
    // RFC 9110 §5.5: a field value carries no control character but a
    // horizontal tab.
    TestServer srv;
    std::string req = "POST /echo HTTP/1.1\r\n";
    req += "Host: 127.0.0.1\r\n";
    req += "Transfer-Encoding: chunked\r\n";
    req += "\r\n";
    req += "5\r\nhello\r\n";
    req += "0\r\n";
    req += "X-Checksum: 12\x01\r\n";
    req += "\r\n";
    const std::string res = RawClient(srv.port()).request(req);
    assert(status_of(res) == 400);
    assert(body_of(res).find("malformed trailer field") != std::string::npos);
}

void test_an_expect_list_that_starts_with_100_continue_is_honoured() {
    // RFC 9110 §10.1.1: the Expect header carries a list of
    // expectations. The interim response is owed when the first one of
    // the list asks for it.
    TestServer srv;
    std::string req = "POST /echo HTTP/1.1\r\n";
    req += "Host: 127.0.0.1\r\n";
    req += "Transfer-Encoding: chunked\r\n";
    req += "Expect: 100-continue, something-else\r\n";
    req += "\r\n";
    req += "5\r\nhello\r\n";
    req += "0\r\n\r\n";
    const std::string res = RawClient(srv.port()).request(req);
    // The answer starts with the interim response, so the final status
    // is the last status line of the exchange.
    assert(res.find("100 Continue") != std::string::npos);
    assert(res.find("200 OK") != std::string::npos);
    assert(final_body_of(res) == "hello");
}

void test_a_body_over_the_limit_is_refused() {
    // A body that is bigger than the limit is refused. Here the body
    // is framed with the chunked coding; the announced length is
    // covered by the framing tests.
    TestServer srv;
    std::string req = "POST /echo HTTP/1.1\r\n";
    req += "Host: 127.0.0.1\r\n";
    req += "Transfer-Encoding: chunked\r\n";
    req += "\r\n";
    req += "FFFFFFFF\r\n";
    const std::string res = RawClient(srv.port()).request(req);
    assert(status_of(res) == 413);
    assert(body_of(res).find("request body too large") != std::string::npos);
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

void test_a_parameterised_chunked_coding_is_refused() {
    // RFC 9112 §7.1: the chunked coding does not define any parameter,
    // so a parameterised chunked is a malformed transfer coding and not
    // an unknown one.
    // The whitespace before the ";" is optional (RFC 9110 §10.1.1), so
    // both spellings have to be refused the same way.
    const char* const spellings[] = {"chunked;q=1", "chunked ;q=1"};
    for (const char* const spelling : spellings) {
        TestServer srv;
        std::string req = "POST /echo HTTP/1.1\r\n";
        req += "Host: 127.0.0.1\r\n";
        req += std::string("Transfer-Encoding: ") + spelling + "\r\n";
        req += "\r\n";
        req += "5\r\nhello\r\n0\r\n\r\n";
        const std::string res = RawClient(srv.port()).request(req);
        assert(status_of(res) == 400);
        assert(body_of(res).find("malformed Transfer-Encoding") != std::string::npos);
    }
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
    test_a_parameterised_chunked_coding_is_refused();
    test_a_chunked_request_on_http_1_0_is_refused();
    test_a_large_chunked_body_is_delivered();
    test_a_malformed_chunk_extension_is_refused();
    test_a_quoted_chunk_extension_value_is_accepted();
    test_every_forbidden_trailer_field_is_refused();
    test_a_trailer_value_with_a_control_character_is_refused();
    test_an_expect_list_that_starts_with_100_continue_is_honoured();
    test_a_body_over_the_limit_is_refused();
    test_a_100_continue_expectation_is_honoured_in_any_position();
    test_an_http_1_0_client_gets_no_interim_response();
    test_an_unknown_expectation_is_refused();
    test_a_parameterised_100_continue_expectation_is_refused();
    test_an_empty_expectation_is_not_refused();
    test_an_empty_member_in_an_expectation_list_is_not_refused();
    test_an_unknown_expectation_is_refused_before_the_body_is_read();
    test_an_unknown_transfer_coding_is_refused();
    test_an_unknown_coding_in_front_of_the_chunked_one_is_refused();
    test_duplicate_transfer_encoding_headers_are_refused();
    test_a_chunk_size_with_too_many_digits_is_refused();
    test_the_chunk_data_is_decoded_while_it_arrives();
    test_the_decoder_decodes_a_body_that_arrives_in_one_piece();
    test_a_body_that_arrives_in_many_chunks_is_decoded();
    test_a_whitespace_after_the_extension_semicolon_is_accepted();
    test_a_quoted_extension_value_with_a_control_character_is_refused();
    test_a_trailer_field_that_is_not_forbidden_is_accepted();
    std::printf("http chunked tests ok\n");
    return 0;
}
