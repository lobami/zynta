#pragma once

// =============================================================================
// zynta — minimal BSD-socket HTTP server
// =============================================================================
// Why hand-rolled instead of using a library?
//   * Zero external deps. Building zynta should require nothing more than
//     clang and a POSIX-y system. No libuv, no Crow, no Boost.Beast.
//   * Same compiler, same warnings, same C++17 dialect as the rest of the
//     Novis ecosystem.
//   * The server is small (~300 LOC). It does HTTP/1.1, persistent
//     connections, and a worker thread per request. It does NOT do TLS,
//     chunked transfer, or HTTP/2 — those are out of scope for the Phase-1
//     framework. Plug in a real server (cpp-httplib, Crow) for those later.
//
// Threading model: one accept() thread + a fixed worker pool. Each request
// runs on a worker; the handler returns a Response which we serialize and
// write back on the same worker thread.

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <queue>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "zynta_json.h"

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#ifndef POLLRDNORM
#define POLLRDNORM 0x0100
#endif
typedef int socklen_t;
#define ZYNTA_CLOSESOCK closesocket
#define ZYNTA_SOCK_ERR WSAGetLastError()
#define ZYNTA_SOCK_EINTR WSAEINTR
#define ZYNTA_SOCK_EAGAIN WSAEWOULDBLOCK
#define ZYNTA_SEND_FLAGS 0
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#define ZYNTA_CLOSESOCK close
#define ZYNTA_SOCK_ERR errno
#define ZYNTA_SOCK_EINTR EINTR
#define ZYNTA_SOCK_EAGAIN EAGAIN
// Never let a write to a peer that already went away raise SIGPIPE and
// kill the whole server process.
#ifdef MSG_NOSIGNAL
#define ZYNTA_SEND_FLAGS MSG_NOSIGNAL
#else
#define ZYNTA_SEND_FLAGS 0
#endif
#endif

namespace zynta {

// ---- HTTP value types -----------------------------------------------------

// Lowercase an ASCII string. Deliberately not std::tolower, which honours
// the active C locale: header field names are ASCII tokens (RFC 9110
// §5.6.2) and must not change with the process locale.
inline std::string ascii_lower(const std::string& s) {
    std::string out(s);
    for (char& c : out) {
        if (c >= 'A' && c <= 'Z') c = char(c - 'A' + 'a');
    }
    return out;
}

// HTTP field names are case-insensitive (RFC 9110 §5.1): "Content-Length"
// and "content-length" name the very same field. A std::map with the
// default comparator treats them as two different keys, so a client that
// lowercases its headers (HTTP/2 clients must; proxies and libraries
// commonly do) would have its request body silently dropped and its JSON
// body never parsed. We use a case-insensitive comparator instead, so a
// lookup finds the field whatever spelling the peer used.
struct CaseInsensitiveLess {
    bool operator()(const std::string& a, const std::string& b) const {
        return std::lexicographical_compare(
            a.begin(), a.end(), b.begin(), b.end(),
            [](char x, char y) {
                const char fx = (x >= 'A' && x <= 'Z') ? char(x - 'A' + 'a') : x;
                const char fy = (y >= 'A' && y <= 'Z') ? char(y - 'A' + 'a') : y;
                return fx < fy;
            });
    }
};

// Header field map. The key keeps the spelling the peer used (the first
// spelling wins), but lookups ignore case.
using HeaderMap = std::map<std::string, std::string, CaseInsensitiveLess>;

// Limits. A request whose head or body is bigger than this is rejected
// instead of being buffered in memory.
constexpr std::size_t kMaxHeadBytes = 64 * 1024;
constexpr std::size_t kMaxBodyBytes = 10 * 1024 * 1024;

// How long a single request may stall before the connection is dropped.
constexpr int kRecvTimeoutMs = 15000;

// The reason phrase that goes with a status code (RFC 9110 §15.1). Only
// the codes this server can actually emit are listed.
inline const char* http_reason_phrase(int status) {
    switch (status) {
        case 200: return "OK";
        case 201: return "Created";
        case 202: return "Accepted";
        case 204: return "No Content";
        case 206: return "Partial Content";
        case 301: return "Moved Permanently";
        case 302: return "Found";
        case 303: return "See Other";
        case 304: return "Not Modified";
        case 307: return "Temporary Redirect";
        case 308: return "Permanent Redirect";
        case 400: return "Bad Request";
        case 401: return "Unauthorized";
        case 403: return "Forbidden";
        case 404: return "Not Found";
        case 405: return "Method Not Allowed";
        case 408: return "Request Timeout";
        case 409: return "Conflict";
        case 411: return "Length Required";
        case 413: return "Content Too Large";
        case 414: return "URI Too Long";
        case 415: return "Unsupported Media Type";
        case 422: return "Unprocessable Content";
        case 429: return "Too Many Requests";
        case 431: return "Request Header Fields Too Large";
        case 500: return "Internal Server Error";
        case 501: return "Not Implemented";
        case 502: return "Bad Gateway";
        case 503: return "Service Unavailable";
        case 504: return "Gateway Timeout";
        case 505: return "HTTP Version Not Supported";
        default:  return "Unknown";
    }
}

// The media type of a Content-Type value, lowercased and stripped of its
// parameters (RFC 9110 §8.3): "Application/JSON; charset=utf-8" gives
// "application/json". Media types are case-insensitive.
inline std::string http_media_type(const std::string& content_type) {
    const std::size_t semi = content_type.find(';');
    std::string type = content_type.substr(0, semi);
    const std::size_t b = type.find_first_not_of(" \t");
    if (b == std::string::npos) return "";
    const std::size_t e = type.find_last_not_of(" \t");
    type = type.substr(b, e - b + 1);
    return ascii_lower(type);
}

// Trim the optional whitespace (OWS) around a field value (RFC 9110 §5.5).
inline std::string trim_ows(const std::string& s) {
    std::size_t b = s.find_first_not_of(" \t");
    if (b == std::string::npos) return "";
    std::size_t e = s.find_last_not_of(" \t");
    return s.substr(b, e - b + 1);
}

// A field name is a token (RFC 9110 §5.6.2): only the characters below
// may appear, and a token must not be empty.
inline bool is_token(const std::string& s) {
    if (s.empty()) return false;
    for (char c : s) {
        // The set is spelled out instead of using std::strchr: strchr
        // also matches the terminating NUL of the set, so a NUL byte in
        // the field name or the method was accepted as a valid token.
        const unsigned char u = static_cast<unsigned char>(c);
        const bool ok = (u >= 'a' && u <= 'z') || (u >= 'A' && u <= 'Z') ||
                        (u >= '0' && u <= '9') || u == '!' || u == '#' ||
                        u == '$' || u == '%' || u == '&' || u == '\'' ||
                        u == '*' || u == '+' || u == '-' || u == '.' ||
                        u == '^' || u == '_' || u == '`' || u == '|' ||
                        u == '~';
        if (!ok) return false;
    }
    return true;
}

// A Content-Length value must be 1*DIGIT (RFC 9110 §8.6): no sign, no
// whitespace, no other characters. Returns false for anything else.
inline bool parse_content_length(const std::string& text, std::uint64_t& out) {
    if (text.empty()) return false;
    std::uint64_t value = 0;
    for (char c : text) {
        if (c < '0' || c > '9') return false;
        const std::uint64_t digit = std::uint64_t(c - '0');
        if (value > (UINT64_MAX - digit) / 10) return false;  // overflow
        value = value * 10 + digit;
    }
    out = value;
    return true;
}

struct Request {
    std::string method;     // "GET", "POST", ...
    std::string path;       // "/users/42"
    std::string query;      // raw query string after '?'
    HeaderMap headers;      // field names are matched case-insensitively
    std::string body;
    ValuePtr json_body;     // parsed if Content-Type is application/json
};

struct Response {
    int status = 200;
    // Empty means "derive the reason phrase from the status code"; the
    // serializer fills it in from http_reason_phrase().
    std::string reason;
    HeaderMap headers;
    std::string body;

    // Convenience: JSON response (sets Content-Type and serializes the value).
    static Response json(int code, const std::string& reason_text, const ValuePtr& v) {
        Response r;
        r.status = code;
        r.reason = reason_text;
        r.headers["Content-Type"] = "application/json";
        r.body = json_stringify(v, JsonStyle::Compact);
        return r;
    }
};

// Handler signature: take a Request, return a Response. Handlers run on
// worker threads, so they must be thread-safe.
using Handler = std::function<Response(const Request&)>;

// ---- Worker pool ---------------------------------------------------------

class WorkerPool {
public:
    explicit WorkerPool(std::size_t n) {
        for (std::size_t i = 0; i < n; ++i) {
            workers_.emplace_back([this]{ run(); });
        }
    }
    ~WorkerPool() {
        {
            std::lock_guard<std::mutex> lk(mu_);
            stop_ = true;
        }
        cv_.notify_all();
        for (auto& t : workers_) if (t.joinable()) t.join();
    }
    void submit(std::function<void()> job) {
        {
            std::lock_guard<std::mutex> lk(mu_);
            queue_.push(std::move(job));
        }
        cv_.notify_one();
    }
private:
    void run() {
        while (true) {
            std::function<void()> job;
            {
                std::unique_lock<std::mutex> lk(mu_);
                cv_.wait(lk, [this]{ return stop_ || !queue_.empty(); });
                if (stop_ && queue_.empty()) return;
                job = std::move(queue_.front());
                queue_.pop();
            }
            try { job(); } catch (...) {}
        }
    }
    std::vector<std::thread> workers_;
    std::queue<std::function<void()>> queue_;
    std::mutex mu_;
    std::condition_variable cv_;
    bool stop_ = false;
};

// ---- Route matching -------------------------------------------------------

// Routes are exact-match on the path. We don't do regex or path params in
// Phase 1 — handlers can read req.query for ?id=42 style.
struct Route {
    std::string method;
    std::string path;
    Handler handler;
};

class Router {
public:
    void add(const std::string& method, const std::string& path, Handler h) {
        routes_.push_back({method, path, std::move(h)});
    }
    bool dispatch(const Request& req, Response& res) const {
        for (const auto& r : routes_) {
            if (r.method == req.method && r.path == req.path) {
                res = r.handler(req);
                return true;
            }
        }
        res = Response{404, "Not Found", {}, "{\"error\": \"not found\"}"};
        res.headers["Content-Type"] = "application/json";
        return false;
    }
    std::size_t size() const { return routes_.size(); }
private:
    std::vector<Route> routes_;
};

// ---- HTTP server ---------------------------------------------------------

class Server {
public:
    Server() : pool_(std::max<std::size_t>(2, std::thread::hardware_concurrency())) {}

    Router& router() { return router_; }

    // Bind to host:port and serve until stop() is called. Blocks the
    // current thread. Throws std::runtime_error on bind/listen failure.
    void run(const std::string& host, int port) {
        const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
        if (fd < 0) throw std::runtime_error("socket() failed");

        int yes = 1;
        ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));

        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(port);
        if (host.empty() || host == "0.0.0.0") {
            addr.sin_addr.s_addr = htonl(INADDR_ANY);
        } else {
            ::inet_pton(AF_INET, host.c_str(), &addr.sin_addr);
        }
        if (::bind(fd, (sockaddr*)&addr, sizeof(addr)) < 0) {
            ZYNTA_CLOSESOCK(fd);
            throw std::runtime_error("bind() failed on " + host + ":" +
                                     std::to_string(port));
        }
        if (::listen(fd, 64) < 0) {
            ZYNTA_CLOSESOCK(fd);
            throw std::runtime_error("listen() failed");
        }
        // Report the port the OS actually assigned (relevant when the
        // caller asked for port 0).
        sockaddr_in bound{};
        socklen_t bound_len = sizeof(bound);
        if (::getsockname(fd, (sockaddr*)&bound, &bound_len) == 0) {
            bound_port_.store(ntohs(bound.sin_port), std::memory_order_release);
        } else {
            bound_port_.store(port, std::memory_order_release);
        }
        std::printf("zynta: serving on http://%s:%d\n",
                    host.empty() ? "0.0.0.0" : host.c_str(),
                    bound_port_.load(std::memory_order_acquire));
        std::fflush(stdout);

        while (!stop_.load(std::memory_order_acquire)) {
            // Poll the listening socket instead of blocking in accept() so
            // that stop() is noticed promptly.
#ifdef _WIN32
            WSAPOLLFD pfd{};
            pfd.fd = fd;
            pfd.events = POLLRDNORM;
            const int ready = ::WSAPoll(&pfd, 1, 200);
#else
            struct pollfd pfd{};
            pfd.fd = fd;
            pfd.events = POLLIN;
            const int ready = ::poll(&pfd, 1, 200);
#endif
            if (ready < 0) {
                if (ZYNTA_SOCK_ERR == ZYNTA_SOCK_EINTR) continue;
                break;
            }
            if (ready == 0) continue;
            sockaddr_in cli{};
            socklen_t clilen = sizeof(cli);
            int cfd = ::accept(fd, (sockaddr*)&cli, &clilen);
            if (cfd < 0) {
                if (stop_.load(std::memory_order_acquire)) break;
                if (ZYNTA_SOCK_ERR == ZYNTA_SOCK_EINTR) continue;
                continue;
            }
            pool_.submit([this, cfd]{ handle_client(cfd); });
        }
        ZYNTA_CLOSESOCK(fd);
    }

    void stop() {
        // The accept loop polls the listening socket, so it notices the
        // flag within a fraction of a second.
        stop_.store(true, std::memory_order_release);
    }

    // The port the server is actually listening on. Useful when run() was
    // called with port 0, which asks the OS for a free ephemeral port.
    int bound_port() const { return bound_port_.load(std::memory_order_acquire); }

private:
    // Read until "\r\n\r\n" then the Content-Length body. Single-shot
    // requests; we don't do chunked or HTTP keep-alive pipelining.
    //
    // The framing follows RFC 9112 §6: the request head is delimited by
    // CRLFCRLF and the body is delimited by Content-Length (or chunked
    // transfer coding, which this server does not implement). Anything
    // that does not fit that grammar is answered with an error status
    // instead of being silently reinterpreted.
    // Entry point for one connection. It owns the socket: whatever
    // happens inside handle_client_request -- including an exception
    // thrown by a user handler -- the client gets an answer and the file
    // descriptor is closed exactly once.
    void handle_client(int cfd) {
        try {
            handle_client_request(cfd);
        } catch (const std::exception& e) {
            // A handler that throws must not take the connection (or the
            // descriptor) down with it: the client would wait forever and
            // the server would leak one descriptor per failing request.
            fail(cfd, 500, "internal server error");
        } catch (...) {
            fail(cfd, 500, "internal server error");
        }
        // Bytes the peer sent past the end of this message (this server
        // does not pipeline) would still be queued. Closing with unread
        // data pending makes the kernel send an RST, which would discard
        // the response we just wrote, so drain first.
        drain_socket(cfd);
        ZYNTA_CLOSESOCK(cfd);
    }

    void handle_client_request(int cfd) {
        configure_socket(cfd);

        std::string raw;
        char buf[8192];
        std::size_t head_end = std::string::npos;
        // Read the head, bounded so a client cannot make us buffer
        // without limit.
        while (true) {
            head_end = raw.find("\r\n\r\n");
            if (head_end != std::string::npos) break;
            if (raw.size() > kMaxHeadBytes) {
                fail(cfd, 431, "request head too large");
                return;
            }
            ssize_t n = ::recv(cfd, buf, sizeof(buf), 0);
            if (n < 0) {
                if (ZYNTA_SOCK_ERR == ZYNTA_SOCK_EINTR) continue;
                if (ZYNTA_SOCK_ERR == ZYNTA_SOCK_EAGAIN) {
                    fail(cfd, 408, "request head timeout");
                    return;
                }
                return;
            }
            if (n == 0) {
                // The peer closed the connection before sending a
                // complete request head. There is nobody left to answer.
                return;
            }
            raw.append(buf, static_cast<std::size_t>(n));
        }
        if (head_end > kMaxHeadBytes) {
            fail(cfd, 431, "request head too large");
            return;
        }
        std::string headers = raw.substr(0, head_end);
        std::string body = raw.substr(head_end + 4);

        // Parse request line: METHOD SP REQUEST-TARGET SP HTTP-VERSION
        //
        // The three parts are separated by exactly one SP and there must
        // be no fourth token (RFC 9112 §3): a request line with extra
        // tokens, or a version like "HTTP/1.1x", is malformed and is
        // answered with 400 instead of being half-interpreted.
        Request req;
        std::istringstream hs(headers);
        std::string version;
        std::string request_line;
        std::getline(hs, request_line);
        if (!request_line.empty() && request_line.back() == '\r') {
            request_line.pop_back();
        }
        const std::size_t sp1 = request_line.find(' ');
        const std::size_t sp2 = sp1 == std::string::npos
                                   ? std::string::npos
                                   : request_line.find(' ', sp1 + 1);
        if (sp1 == std::string::npos || sp2 == std::string::npos) {
            fail(cfd, 400, "malformed request line");
            return;
        }
        // A fourth token means the request line is not what it claims.
        if (request_line.find(' ', sp2 + 1) != std::string::npos) {
            fail(cfd, 400, "malformed request line");
            return;
        }
        req.method = request_line.substr(0, sp1);
        req.path = request_line.substr(sp1 + 1, sp2 - sp1 - 1);
        version = request_line.substr(sp2 + 1);
        if (!is_token(req.method) || req.path.empty()) {
            fail(cfd, 400, "malformed request line");
            return;
        }
        // The request target may only carry visible ASCII characters
        // (RFC 9112 §3.2).
        for (char c : req.path) {
            const unsigned char u = static_cast<unsigned char>(c);
            if (u <= 0x20 || u >= 0x7F) {
                fail(cfd, 400, "malformed request target");
                return;
            }
        }
        if (version.compare(0, 5, "HTTP/") != 0) {
            fail(cfd, 400, "malformed HTTP version");
            return;
        }
        // This server speaks HTTP/1.0 and HTTP/1.1 only; anything else
        // is a version it cannot serve (RFC 9110 §15.6).
        if (version != "HTTP/1.0" && version != "HTTP/1.1") {
            fail(cfd, 505, "unsupported HTTP version");
            return;
        }

        // Header fields. Field names are matched case-insensitively
        // (RFC 9110 §5.1), so req.headers is a case-insensitive map.
        std::string line;
        std::size_t content_length_fields = 0;
        std::string content_length_value;
        std::size_t host_fields = 0;
        bool has_transfer_encoding = false;
        while (std::getline(hs, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (line.empty()) break;
            // Obsolete line folding (RFC 9112 §5.2) is not supported.
            if (line[0] == ' ' || line[0] == '\t') {
                fail(cfd, 400, "obsolete header line folding");
                return;
            }
            auto colon = line.find(':');
            if (colon == std::string::npos) {
                fail(cfd, 400, "malformed header field");
                return;
            }
            std::string k = line.substr(0, colon);
            std::string v = trim_ows(line.substr(colon + 1));
            if (!is_token(k)) {
                fail(cfd, 400, "malformed header field name");
                return;
            }
            // The header map is case-insensitive, so a field sent twice
            // under different spellings collapses into one entry. The
            // counters below therefore have to be tracked while parsing,
            // not by looking at the map afterwards.
            const std::string lk = ascii_lower(k);
            if (lk == "content-length") {
                // A repeated Content-Length is invalid regardless of
                // whether the values agree (RFC 9112 §6.3), and a
                // disagreement is a request smuggling vector.
                if (content_length_fields > 0) {
                    fail(cfd, 400, v == content_length_value
                                       ? "duplicate Content-Length headers"
                                       : "conflicting Content-Length headers");
                    return;
                }
                content_length_fields++;
                content_length_value = v;
            } else if (lk == "host") {
                host_fields++;
            } else if (lk == "transfer-encoding") {
                has_transfer_encoding = true;
            }
            req.headers[k] = v;
        }

        // Split path and query
        auto q = req.path.find('?');
        if (q != std::string::npos) {
            req.query = req.path.substr(q + 1);
            req.path = req.path.substr(0, q);
        }

        // A HTTP/1.1 request must carry exactly one Host field
        // (RFC 9112 §3.2).
        if (version == "HTTP/1.1") {
            if (host_fields != 1) {
                fail(cfd, 400, "missing or duplicate Host header");
                return;
            }
        }

        // Body framing (RFC 9112 §6.1 / §6.3).
        if (has_transfer_encoding) {
            // A request with both Transfer-Encoding and Content-Length is
            // a smuggling attempt and must be rejected (RFC 9112 §6.1).
            if (content_length_fields > 0) {
                fail(cfd, 400, "Transfer-Encoding with Content-Length");
                return;
            }
            // Chunked transfer coding is not implemented yet.
            fail(cfd, 501, "Transfer-Encoding is not supported");
            return;
        }

        std::uint64_t want = 0;
        if (content_length_fields > 0) {
            if (!parse_content_length(content_length_value, want)) {
                fail(cfd, 400, "invalid Content-Length");
                return;
            }
            if (want > kMaxBodyBytes) {
                fail(cfd, 413, "request body too large");
                return;
            }
            // A client that announced a body and waits for permission to
            // send it needs an interim response (RFC 9110 §10.1.1).
            auto expect = req.headers.find("Expect");
            if (expect != req.headers.end() &&
                ascii_lower(trim_ows(expect->second)) == "100-continue") {
                static const char kContinue[] = "HTTP/1.1 100 Continue\r\n\r\n";
                send_all(cfd, kContinue, sizeof(kContinue) - 1);
            }
            while (body.size() < want) {
                ssize_t n = ::recv(cfd, buf, sizeof(buf), 0);
                if (n < 0) {
                    if (ZYNTA_SOCK_ERR == ZYNTA_SOCK_EINTR) continue;
                    if (ZYNTA_SOCK_ERR == ZYNTA_SOCK_EAGAIN) {
                        fail(cfd, 408, "request body timeout");
                        return;
                    }
                    return;
                }
                if (n == 0) {
                    // The peer went away before sending the whole body:
                    // the request is truncated and cannot be served.
                    fail(cfd, 400, "request body truncated");
                    return;
                }
                body.append(buf, static_cast<std::size_t>(n));
            }
            // Bytes past the declared body belong to no message; this
            // server does not pipeline, so they are dropped.
            body.resize(static_cast<std::size_t>(want));
        } else if (!body.empty()) {
            // Without Content-Length or Transfer-Encoding the request has
            // no body (RFC 9112 §6.3), so trailing bytes are a framing
            // error rather than an (unbounded) body.
            fail(cfd, 400, "unexpected bytes after request head");
            return;
        }
        req.body = std::move(body);

        // Parse JSON if applicable. The media type is compared
        // case-insensitively and without its parameters, so both
        // "application/json" and "Application/JSON; charset=utf-8" work.
        auto ct = req.headers.find("Content-Type");
        if (ct != req.headers.end() && !req.body.empty()) {
            const std::string media = http_media_type(ct->second);
            const bool is_json = media == "application/json" ||
                                 (media.size() > 5 &&
                                  media.compare(media.size() - 5, 5, "+json") == 0);
            if (is_json) {
                try { req.json_body = json_parse(req.body); }
                catch (...) { req.json_body = Value::make_null(); }
            }
        }

        // Dispatch
        Response res;
        router_.dispatch(req, res);

        // Serialize response
        std::ostringstream out;
        out << "HTTP/1.1 " << res.status << " "
            << (res.reason.empty() ? http_reason_phrase(res.status) : res.reason)
            << "\r\n";
        if (res.headers.find("Content-Length") == res.headers.end()) {
            out << "Content-Length: " << res.body.size() << "\r\n";
        }
        if (res.headers.find("Connection") == res.headers.end()) {
            out << "Connection: close\r\n";
        }
        for (const auto& [k, v] : res.headers) {
            out << k << ": " << v << "\r\n";
        }
        out << "\r\n" << res.body;
        std::string raw_out = out.str();
        send_all(cfd, raw_out.data(), raw_out.size());
    }

    // Send a short error response. Used for every request that does not
    // fit the framing grammar. The connection is closed by the caller
    // (handle_client), which owns the descriptor.
    void fail(int cfd, int status, const std::string& detail) {
        Response res;
        res.status = status;
        res.reason = http_reason_phrase(status);
        res.headers["Content-Type"] = "application/json";
        res.body = json_stringify(
            Value::make_dict({{"error", Value::make_string(detail)}}),
            JsonStyle::Compact);
        std::ostringstream out;
        out << "HTTP/1.1 " << res.status << " " << res.reason << "\r\n";
        out << "Content-Type: " << res.headers["Content-Type"] << "\r\n";
        out << "Content-Length: " << res.body.size() << "\r\n";
        out << "Connection: close\r\n";
        out << "\r\n" << res.body;
        std::string raw_out = out.str();
        send_all(cfd, raw_out.data(), raw_out.size());
    }

    // Give the connection a receive deadline so a client that stalls
    // mid-request cannot pin a worker thread forever.
    void configure_socket(int cfd) {
#ifdef _WIN32
        DWORD tv = kRecvTimeoutMs;
        ::setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO,
                     reinterpret_cast<const char*>(&tv), sizeof(tv));
#else
        struct timeval tv;
        tv.tv_sec = kRecvTimeoutMs / 1000;
        tv.tv_usec = (kRecvTimeoutMs % 1000) * 1000;
        ::setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
#ifndef MSG_NOSIGNAL
        // macOS/BSD have no MSG_NOSIGNAL; the equivalent is a socket
        // option that suppresses SIGPIPE for this connection.
        int one = 1;
        ::setsockopt(cfd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
#endif
    }

    // Read and discard whatever the peer still has queued. A socket
    // closed while unread data is pending makes the kernel send an RST,
    // which would throw away the response we just wrote. Draining first
    // keeps the response deliverable.
    //
    // The drain must not block: the peer may have nothing more to send.
    // A zero-timeout select() says whether there is anything to read,
    // which is portable in a way that MSG_DONTWAIT alone is not.
    static void drain_socket(int cfd) {
        char scratch[4096];
        for (int i = 0; i < 64; ++i) {
#ifdef _WIN32
            fd_set rdf;
            FD_ZERO(&rdf);
            FD_SET(cfd, &rdf);
            struct timeval tv;
            tv.tv_sec = 0;
            tv.tv_usec = 0;
            if (::select(cfd + 1, &rdf, nullptr, nullptr, &tv) <= 0) break;
#else
            struct pollfd pfd{};
            pfd.fd = cfd;
            pfd.events = POLLIN;
            if (::poll(&pfd, 1, 0) <= 0) break;
#endif
            const ssize_t n = ::recv(cfd, scratch, sizeof(scratch), 0);
            if (n <= 0) break;
        }
    }

    // Write the whole buffer, retrying on partial writes and EINTR.
    static void send_all(int cfd, const char* data, std::size_t len) {
        std::size_t sent = 0;
        while (sent < len) {
            ssize_t n = ::send(cfd, data + sent, len - sent, ZYNTA_SEND_FLAGS);
            if (n < 0) {
                if (ZYNTA_SOCK_ERR == ZYNTA_SOCK_EINTR) continue;
                return;
            }
            if (n == 0) return;
            sent += static_cast<std::size_t>(n);
        }
    }

    std::atomic<int> bound_port_{0};
    std::atomic<bool> stop_{false};
    Router router_;
    WorkerPool pool_;
};

} // namespace zynta
