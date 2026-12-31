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
//     connections, and a worker thread per request. It does NOT do TLS
//     or HTTP/2 — those are out of scope for the Phase-1 framework. Plug
//     in a real server (cpp-httplib, Crow) for those later.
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
#include <exception>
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
#define ZYNTA_SOCK_ETIMEDOUT WSAETIMEDOUT
#define ZYNTA_SHUT_WR SD_SEND
#define ZYNTA_SEND_FLAGS 0
// gai_strerror() does not exist on Windows; the WSA variant is spelled
// differently there.
#define ZYNTA_GAI_STRERROR(rc) gai_strerrorA(rc)
#else
#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#define ZYNTA_CLOSESOCK close
#define ZYNTA_SOCK_ERR errno
#define ZYNTA_SOCK_EINTR EINTR
#define ZYNTA_SOCK_EAGAIN EAGAIN
#define ZYNTA_SOCK_ETIMEDOUT ETIMEDOUT
#define ZYNTA_SHUT_WR SHUT_WR
#define ZYNTA_GAI_STRERROR(rc) ::gai_strerror(rc)
// Never let a write to a peer that already went away raise SIGPIPE and
// kill the whole server process.
#ifdef MSG_NOSIGNAL
#define ZYNTA_SEND_FLAGS MSG_NOSIGNAL
#else
#define ZYNTA_SEND_FLAGS 0
#endif
#endif

namespace zynta {

// A socket operation timed out.
//
// On POSIX a SO_RCVTIMEO/SO_SNDTIMEO expiry surfaces as EAGAIN; on
// Windows it is WSAETIMEDOUT, *not* WSAEWOULDBLOCK. Both have to be
// recognised as a timeout, otherwise the Windows build closes the
// connection without ever answering the client.
inline bool sock_timed_out() {
    return ZYNTA_SOCK_ERR == ZYNTA_SOCK_EAGAIN ||
           ZYNTA_SOCK_ERR == ZYNTA_SOCK_ETIMEDOUT;
}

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

// How long a write may block. A client that never reads its response
// would otherwise pin a worker thread and a descriptor for good.
constexpr int kSendTimeoutMs = 15000;

// The total time the *request* may take (reading the head and the
// body). SO_RCVTIMEO is only an idle timeout: a client that keeps
// trickling one byte every few seconds would hold a worker forever
// without an overall deadline.
constexpr int kRequestDeadlineMs = 30000;

// The total time the *response* may take to be written. This budget
// starts when the write begins, not when the request arrived: a handler
// that is slow must still get its answer, and a peer that cannot keep up
// with the transfer is disconnected instead of pinning the worker.
constexpr int kWriteDeadlineMs = 30000;

// How much unread client data is drained before the socket is closed.
// Closing a socket with unread data pending makes the kernel send an
// RST, which can throw away the response we just wrote.
constexpr std::size_t kMaxDrainBytes = 16 * 1024 * 1024;

// The drain must not keep a worker busy forever: a peer that keeps
// streaming gets at most this long to be read out.
constexpr int kDrainTimeoutMs = 1000;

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
        case 100: return "Continue";
        case 101: return "Switching Protocols";
        case 102: return "Processing";
        case 103: return "Early Hints";
        case 203: return "Non-Authoritative Information";
        case 205: return "Reset Content";
        case 207: return "Multi-Status";
        case 208: return "Already Reported";
        case 226: return "IM Used";
        case 300: return "Multiple Choices";
        case 305: return "Use Proxy";
        case 402: return "Payment Required";
        case 406: return "Not Acceptable";
        case 407: return "Proxy Authentication Required";
        case 410: return "Gone";
        case 412: return "Precondition Failed";
        case 416: return "Range Not Satisfiable";
        case 417: return "Expectation Failed";
        case 418: return "I'm a teapot";
        case 421: return "Misdirected Request";
        case 423: return "Locked";
        case 424: return "Failed Dependency";
        case 425: return "Too Early";
        case 426: return "Upgrade Required";
        case 428: return "Precondition Required";
        case 451: return "Unavailable For Legal Reasons";
        case 506: return "Variant Also Negotiates";
        case 507: return "Insufficient Storage";
        case 508: return "Loop Detected";
        case 510: return "Not Extended";
        case 511: return "Network Authentication Required";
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

// Replace every byte sequence that is not valid UTF-8 with U+FFFD.
//
// The JSON parser quotes the offending token in its error message, so
// that message can carry raw bytes the client sent. A response body is
// JSON text, and JSON text is UTF-8 (RFC 8259 section 8.1): a body
// with a stray byte in it is not JSON at all, so a client that decodes
// the answer as UTF-8 would fail on the error it was sent. A byte that
// is not part of a valid sequence is replaced by the replacement
// character, the same way the parser replaces an unpaired surrogate.
inline std::string utf8_sanitize(const std::string& s) {
    static const char kReplacement[] = "\xEF\xBF\xBD";
    std::string out;
    out.reserve(s.size());
    std::size_t i = 0;
    while (i < s.size()) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        // How many bytes the sequence claims, and the range the first
        // byte may not exceed for that length (RFC 3629 section 3): the
        // ranges rule out the overlong forms, so a sequence that is
        // only "not too long" but not the shortest form is rejected
        // too.
        std::size_t need = 0;
        unsigned char lo = 0x80, hi = 0xBF;
        if (c < 0x80) {
            out += static_cast<char>(c);
            ++i;
            continue;
        } else if (c >= 0xC2 && c <= 0xDF) {
            need = 2;
        } else if (c >= 0xE0 && c <= 0xEF) {
            need = 3;
            // The second byte of a three byte sequence is narrower: it
            // may not be a continuation byte that would make the
            // sequence overlong (E0 80..9F), and it may not be a UTF-16
            // surrogate half (ED A0..BF), which has no UTF-8 encoding.
            if (c == 0xE0) lo = 0xA0;
            if (c == 0xED) hi = 0x9F;
        } else if (c >= 0xF0 && c <= 0xF4) {
            need = 4;
            if (c == 0xF0) lo = 0x90;   // no overlong four byte form
            if (c == 0xF4) hi = 0x8F;   // no code point above U+10FFFF
        } else {
            out += kReplacement;
            ++i;
            continue;
        }
        if (i + need > s.size()) {
            out += kReplacement;
            ++i;
            continue;
        }
        bool ok = true;
        for (std::size_t k = 1; k < need; ++k) {
            const unsigned char cc = static_cast<unsigned char>(s[i + k]);
            const unsigned char clo = (k == 1) ? lo : 0x80;
            const unsigned char chi = (k == 1) ? hi : 0xBF;
            if (cc < clo || cc > chi) { ok = false; break; }
        }
        if (!ok) {
            out += kReplacement;
            ++i;
            continue;
        }
        out.append(s, i, need);
        i += need;
    }
    return out;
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

// The name of a field that must not be sent in the trailer section
// (RFC 9110 §6.5.1): a trailer field that is needed for the framing,
// the routing, the request modifiers, the authentication or the
// response control of the message is not allowed there.
inline bool is_forbidden_trailer_field(const std::string& name) {
    static const char* const kForbidden[] = {
        // Message framing.
        "content-length", "te", "trailer", "transfer-encoding",
        // Routing.
        "host",
        // Request modifiers (controls and conditionals).
        "cache-control", "expect", "max-forwards", "pragma", "range",
        // Authentication.
        "authorization", "cookie", "proxy-authenticate",
        "proxy-authorization",
        // Response control data.
        "age", "expires", "retry-after", "set-cookie", "vary", "warning",
        // Payload processing.
        "content-encoding", "content-range", "content-type",
        // Connection control.
        "connection", "keep-alive", "proxy-connection", "upgrade", "via",
    };
    for (const char* const candidate : kForbidden) {
        if (name == candidate) return true;
    }
    return false;
}

// The chunk extensions of a chunk size line have to be well formed
// (RFC 9112 §7.1.1): the line is a list of ";" separated extensions,
// each with a token name and an optional "=" and a token or quoted
// string value. The extensions are ignored by the server, but a
// malformed one is a malformed framing and is refused.
inline bool chunk_extensions_are_well_formed(const std::string& line,
                                             std::size_t pos) {
    while (pos < line.size()) {
        // The ";" that opens the extension.
        if (line[pos] != ';') return false;
        ++pos;
        // Optional whitespace after the ";" (RFC 9112 §7.1.1).
        while (pos < line.size() && (line[pos] == ' ' || line[pos] == '\t')) {
            ++pos;
        }
        // The name of the extension: a token.
        const std::size_t name_start = pos;
        while (pos < line.size() && line[pos] != '=' && line[pos] != ';' &&
               line[pos] != ' ' && line[pos] != '\t') {
            ++pos;
        }
        if (!is_token(line.substr(name_start, pos - name_start))) return false;
        // Optional whitespace before the "=" of the value.
        while (pos < line.size() && (line[pos] == ' ' || line[pos] == '\t')) {
            ++pos;
        }
        if (pos < line.size() && line[pos] == '=') {
            ++pos;
            while (pos < line.size() && (line[pos] == ' ' || line[pos] == '\t')) {
                ++pos;
            }
            if (pos < line.size() && line[pos] == '"') {
                // A quoted string (RFC 9110 §5.6.4): the bytes up to the
                // closing quote are qdtext, and a quoted pair is a
                // backslash with a horizontal tab, a space, a visible
                // character or an obs-text behind it.
                ++pos;
                while (pos < line.size() && line[pos] != '"') {
                    const unsigned char u = static_cast<unsigned char>(line[pos]);
                    if (line[pos] == '\\') {
                        // A quoted pair: the byte behind the backslash.
                        ++pos;
                        if (pos >= line.size()) return false;
                        const unsigned char e =
                            static_cast<unsigned char>(line[pos]);
                        if (e != '\t' && e != ' ' &&
                            !(e >= 0x21 && e <= 0x7e) && !(e >= 0x80)) {
                            return false;
                        }
                    } else if (u != '\t' && u != ' ' &&
                               !(u >= 0x21 && u <= 0x5b) &&
                               !(u >= 0x5d && u <= 0x7e) && !(u >= 0x80)) {
                        return false;
                    }
                    ++pos;
                }
                if (pos >= line.size()) return false;
                ++pos;
            } else {
                const std::size_t value_start = pos;
                while (pos < line.size() && line[pos] != ';' &&
                       line[pos] != ' ' && line[pos] != '\t') {
                    ++pos;
                }
                if (!is_token(line.substr(value_start, pos - value_start))) {
                    return false;
                }
            }
        }
        // Optional whitespace before the next extension.
        while (pos < line.size() && (line[pos] == ' ' || line[pos] == '\t')) {
            ++pos;
        }
    }
    return true;
}

// The expectations of an Expect header field (RFC 9110 §10.1.1).
//
// The header carries a list of expectations and every one of them may sit
// at any place of it. The only expectation this server knows is the
// 100-continue one, and only without a parameter: an expectation that
// carries a parameter is one the server cannot fulfil, because the
// 100-continue expectation defines none (RFC 9110 §10.1.1).
//
// An empty member of the list is not an expectation: a list may hold
// empty members, and a client that asked for nothing is not asking for
// something the server cannot fulfil.
struct Expectations {
    // Whether the list holds a 100-continue expectation.
    bool can_continue = false;
    // Whether the list holds an expectation the server cannot fulfil.
    bool has_unknown = false;
};

inline Expectations parse_expectations(const std::string& value) {
    Expectations result;
    std::size_t start = 0;
    for (;;) {
        const std::size_t comma = value.find(',', start);
        const std::string item = trim_ows(
            comma == std::string::npos ? value.substr(start)
                                       : value.substr(start, comma - start));
        // An empty member is not an expectation.
        if (!item.empty()) {
            const std::string lowered = ascii_lower(item);
            // A parameter turns the expectation into one the server
            // cannot fulfil.
            const std::size_t parameter = lowered.find_first_of(";=");
            if (parameter == std::string::npos && lowered == "100-continue") {
                result.can_continue = true;
            } else {
                result.has_unknown = true;
            }
        }
        if (comma == std::string::npos) break;
        start = comma + 1;
    }
    return result;
}

// The value of a hexadecimal digit, or -1 if the byte is not one.
inline int hex_digit_value(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

// Whether two spellings of a path name the same escape sequence.
//
// The hexadecimal digits of a percent-encoded octet are case
// insensitive (RFC 3986 §2.1): "%2F" and "%2f" are the same escape, so
// they name the same resource. A route registered with one spelling has
// to answer a request that uses the other.
inline bool same_escape_spelling(const std::string& a, const std::string& b) {
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (a[i] == '%' && b[i] == '%' && i + 2 < a.size()) {
            const int a_hi = hex_digit_value(a[i + 1]);
            const int a_lo = hex_digit_value(a[i + 2]);
            const int b_hi = hex_digit_value(b[i + 1]);
            const int b_lo = hex_digit_value(b[i + 2]);
            if (a_hi >= 0 && a_lo >= 0 && b_hi >= 0 && b_lo >= 0) {
                if (a_hi != b_hi || a_lo != b_lo) return false;
                i += 2;
                continue;
            }
        }
        if (a[i] != b[i]) return false;
    }
    return true;
}

// Whether a route registered with the given path answers a request
// whose path is spelled the given way.
//
// The hexadecimal digits of a percent-encoded octet are case
// insensitive (RFC 3986 §2.1): "%2F" and "%2f" are the same escape, so
// they name the same resource. A route registered with one spelling has
// to answer a request that uses the other.
inline bool route_path_matches(const std::string& route_path,
                               const std::string& spelling) {
    return route_path == spelling || same_escape_spelling(route_path, spelling);
}

// The spelling of a path that the routes of a method are matched
// against.
//
// A request has two spellings of its path: the decoded one, which is
// the name of the resource the client asked for, and the raw one, which
// is the bytes that arrived. A route is matched against one of them
// (see spelling_for() below), and the two are compared differently.
//
// The decoded spelling is compared byte for byte. It is the name of a
// resource, so a percent sign in it is a percent sign of the name and
// not the start of an escape: the paths "/a%2fb" and "/a/b" name two
// different resources, and a request that names one of them must not
// be answered by the route of the other.
//
// The raw spelling is compared escape by escape, so that the case of
// the hexadecimal digits of an escape does not matter (RFC 3986 §2.1).
struct Spelling {
    std::string path;
    bool raw;
};

// Whether a route registered with the given path answers a request
// whose path is spelled the given way.
inline bool spelling_matches(const std::string& route_path,
                              const Spelling& spelling) {
    if (spelling.raw) return route_path_matches(route_path, spelling.path);
    return route_path == spelling.path;
}

// Percent-decode the path part of a request target (RFC 3986 §2.1).
//
// A percent-encoded path has to reach the route it names: a client that
// asks for "/hello%20world" means the resource "/hello world", and a
// server that matches the raw bytes would answer 404 for a resource
// that exists. The same holds for a non-ASCII name that the client
// encoded ("/users/Jos%C3%A9" is the path "/users/José").
//
// Two rules keep this from being a licence to send anything:
//
//  * An escape that is not a valid "%HH" sequence is left alone. A
//    client that sends a bare "%" (or "%zz") gets the path it sent
//    today, instead of a new error status.
//  * A decoded byte that is a control character is refused. The
//    request target may not carry control characters (RFC 9112 §3.2),
//    and decoding happens after that check on the raw bytes, so "%00"
//    would smuggle a NUL into the path. The caller answers 400.
//
// A decoded space (0x20) is allowed: it is the most common escape and
// it is not a control character. A decoded slash (0x2F) is allowed
// too: an encoded slash names a path that contains a slash, like every
// other escape names the byte it encodes.
inline bool percent_decode_path(const std::string& in, std::string& out) {
    out.clear();
    out.reserve(in.size());
    for (std::size_t i = 0; i < in.size(); ++i) {
        const char c = in[i];
        if (c != '%') {
            out.push_back(c);
            continue;
        }
        if (i + 2 >= in.size()) {
            // A truncated escape ("%2" at the end of the target).
            out.push_back(c);
            continue;
        }
        const int hi = hex_digit_value(in[i + 1]);
        const int lo = hex_digit_value(in[i + 2]);
        if (hi < 0 || lo < 0) {
            // Not a valid escape: keep the byte as it arrived.
            out.push_back(c);
            continue;
        }
        const unsigned char byte =
            static_cast<unsigned char>(hi * 16 + lo);
        if (byte < 0x20 || byte == 0x7F) {
            return false;
        }
        out.push_back(static_cast<char>(byte));
        i += 2;
    }
    return true;
}

// The segments of a path, split at the slashes.
inline std::vector<std::string> split_path_segments(const std::string& path) {
    std::vector<std::string> segments;
    std::size_t start = 0;
    while (true) {
        const std::size_t end = path.find('/', start);
        if (end == std::string::npos) {
            segments.push_back(path.substr(start));
            break;
        }
        segments.push_back(path.substr(start, end - start));
        start = end + 1;
    }
    return segments;
}

// Whether decoding the path turned a segment that was not a traversal
// into one.
//
// The path as it arrived is the authority on the structure of the
// request target. A client that sends "/a/../b" asks for a path with a
// ".." segment in it, and that is what the app saw before this change.
// A client that sends "/a/%2e%2e/b" asks for the same path, but the
// escape decodes into a ".." segment that the raw bytes did not carry:
// an app that joins the path onto a filesystem path (or that checks a
// prefix of it) would be walked out of the directory it meant.
//
// Such a request is refused, so decoding can never add a traversal the
// client did not send itself. The caller answers 400.
inline bool decoding_adds_a_traversal_segment(const std::string& raw_path,
                                              const std::string& decoded_path) {
    // The segments are counted, not compared pairwise. Decoding can only
    // add a segment, never remove one: an escape that decodes into a
    // slash ("%2F") splits the segment it was in, and every other
    // escape replaces bytes inside a segment. A raw segment that is a
    // traversal stays one -- "." and ".." carry no escape -- so the
    // number of traversal segments in the decoded path is the number
    // the raw path had plus the number decoding added.
    //
    // A pairwise comparison would not do: an encoded slash shifts the
    // segments that follow it, so the i-th decoded segment is not the
    // i-th raw segment any more. "/a%2Fb/../c" carries a ".." the
    // client sent itself, even though the ".." is the fourth decoded
    // segment and the third raw one.
    std::size_t raw_traversals = 0;
    for (const std::string& segment : split_path_segments(raw_path)) {
        if (segment == "." || segment == "..") ++raw_traversals;
    }
    std::size_t decoded_traversals = 0;
    for (const std::string& segment : split_path_segments(decoded_path)) {
        if (segment == "." || segment == "..") ++decoded_traversals;
    }
    return decoded_traversals > raw_traversals;
}

// Whether the request that is being read is a HEAD request. The method
// is the first token of the request line, so it can be recognised from
// the bytes that have arrived so far -- which matters because a HEAD
// request must not be answered with content (RFC 9110 §9.3.2), not even
// when the request is rejected.
inline bool request_is_head(const std::string& raw) {
    static const char kHead[] = "HEAD";
    const std::size_t n = sizeof(kHead) - 1;
    if (raw.size() < n) return false;
    if (raw.compare(0, n, kHead) != 0) return false;
    // "HEAD" has to be the whole method token: "HEADX" is a different
    // method, not a HEAD request. The token ends at the separator (SP or
    // HTAB) or at the end of the request line, so a request line that
    // is malformed after the method ("HEAD" without a target) is still
    // recognised as a HEAD request and answered without content.
    //
    // The separator has to have arrived before the method is called
    // HEAD: the bytes that have arrived so far may still be the prefix
    // of a longer token ("HEADX"), and a request that is refused before
    // the token is complete must not be answered as if it were a HEAD
    // request. Until the separator shows up the method is unknown, and
    // an unknown method is not a HEAD request.
    if (raw.size() == n) return false;
    const char sep = raw[n];
    return sep == ' ' || sep == '\t' || sep == '\r' || sep == '\n';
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
    std::string path;       // "/users/42" (percent-decoded)
    std::string raw_path;   // the path as it arrived (no query), before decoding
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

    // Convenience: JSON response whose reason phrase is the one that goes
    // with the status code (RFC 9110 §15.1).
    //
    // The three-argument overload above takes the reason phrase as a
    // string, which means the caller has to keep it in step with the
    // status code. A mismatch is not a cosmetic problem: a 404 answered
    // with "Created" tells the client that the request succeeded, and
    // clients (and humans reading a log) read the reason phrase as the
    // server's own description of what happened. This overload derives
    // the phrase from the code so the two cannot drift apart.
    //
    // The phrase is derived when the response is serialized, not when the
    // response is built, so that a handler which builds a response and
    // then changes its status (a common pattern: answer with a 404 and
    // upgrade it to a 500 when the fallback lookup fails) still gets a
    // phrase that matches the status code that reaches the wire. Setting
    // the phrase here would freeze it at build time and let the two drift
    // apart after all ("HTTP/1.1 500 Not Found").
    static Response json(int code, const ValuePtr& v) {
        Response r;
        r.status = code;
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
        // The spelling of the path a route is matched against is
        // decided per method, not for the whole router: see
        // spelling_for() below.
        const Spelling spelling = spelling_for(req, req.method);
        for (const auto& r : routes_) {
            if (r.method == req.method && spelling_matches(r.path, spelling)) {
                res = r.handler(req);
                return true;
            }
        }
        // A HEAD request is answered by the GET handler of the same path
        // (RFC 9110 §9.3.2): "The HEAD method is identical to GET except
        // that the server MUST NOT send content in the response." A
        // server that supports GET SHOULD support HEAD, so a client that
        // only wants the headers (a health check, a cache validator, a
        // link checker) is not told that the resource does not exist.
        //
        // The handler is given a GET request. RFC 9110 §9.3.2 asks for
        // "the same header fields in response to a HEAD request as it
        // would have sent if the request method had been GET", and a
        // handler that branches on the method would otherwise answer
        // the HEAD request differently from the GET it mirrors. The
        // server strips the content afterwards, so the handler does not
        // have to know that the client asked for the headers only.
        if (req.method == "HEAD") {
            const Spelling get_spelling = spelling_for(req, "GET");
            for (const auto& r : routes_) {
                if (r.method == "GET" && spelling_matches(r.path, get_spelling)) {
                    Request get_req = req;
                    get_req.method = "GET";
                    res = r.handler(get_req);
                    return true;
                }
            }
        }
        // The path exists, but not for this method. RFC 9110 §15.5.6
        // asks for 405 with an Allow header that lists the methods the
        // target does support: answering 404 hides the resource from a
        // client that only got the verb wrong (a POST to a read-only
        // collection is the usual case).
        std::vector<std::string> allowed;
        bool has_get = false;
        for (const auto& m : answering_methods(req)) {
            allowed.push_back(m);
            if (m == "GET") has_get = true;
        }
        // A path that answers GET also answers HEAD (RFC 9110 §9.3.2),
        // so HEAD is one of the methods the target supports even when
        // no HEAD route was registered. The Allow header has to name
        // every method the target supports (RFC 9110 §15.5.6), or a
        // client is told it may not use HEAD on a resource that answers
        // it.
        if (has_get && std::find(allowed.begin(), allowed.end(), "HEAD") == allowed.end()) {
            const auto get_it = std::find(allowed.begin(), allowed.end(), "GET");
            allowed.insert(get_it + 1, "HEAD");
        }
        if (!allowed.empty()) {
            std::string allow;
            for (std::size_t i = 0; i < allowed.size(); ++i) {
                if (i) allow += ", ";
                allow += allowed[i];
            }
            // The body is built with the JSON writer, like every other
            // JSON body the server sends, so it cannot drift from the
            // rest of the API (and it stays correct if the message ever
            // has to carry text that needs escaping).
            res = Response{405, http_reason_phrase(405), {},
                           json_stringify(
                               Value::make_dict({{"error", Value::make_string(
                                   "method not allowed")}}),
                               JsonStyle::Compact)};
            res.headers["Content-Type"] = "application/json";
            res.headers["Allow"] = allow;
            return false;
        }
        res = Response{404, http_reason_phrase(404), {},
                       json_stringify(
                           Value::make_dict({{"error", Value::make_string(
                               "not found")}}),
                           JsonStyle::Compact)};
        res.headers["Content-Type"] = "application/json";
        return false;
    }
    std::size_t size() const { return routes_.size(); }
private:
    // The spelling of the path that the routes of the given method are
    // matched against.
    //
    // The decoded path is the ordinary spelling: a client that asks for
    // "/hello%20world" means the resource "/hello world", so the
    // decoded path is what a route is matched against.
    //
    // A route that was registered with the percent-encoded spelling of
    // its path keeps answering too, but only when no route was
    // registered with the decoded spelling. The decoded spelling wins,
    // so a request never depends on the order the routes were added in.
    //
    // The choice is made per method. A route registered with the
    // encoded spelling has to stay reachable even when a route of
    // another method uses the decoded spelling of the same path: the
    // client that asks for the encoded spelling means the resource of
    // that method, and a route of another method must not shadow it.
    //
    // The two spellings are compared differently, and the difference
    // is what keeps a request from reaching the route of another
    // resource. The decoded spelling is compared byte for byte, so
    // that only the route that names the resource the client asked
    // for answers it: a request for "/a%252fb" decodes to the path
    // "/a%2fb", which is not the resource "/a/b" of the route
    // "/a%2Fb". The raw spelling is compared escape by escape, so
    // that the case of the hexadecimal digits of an escape does not
    // matter.
    Spelling spelling_for(const Request& req, const std::string& method) const {
        for (const auto& r : routes_) {
            if (r.method == method && r.path == req.path) return Spelling{req.path, false};
        }
        if (!req.raw_path.empty() && req.raw_path != req.path) {
            for (const auto& r : routes_) {
                if (r.method == method && route_path_matches(r.path, req.raw_path)) {
                    return Spelling{req.raw_path, true};
                }
            }
        }
        return Spelling{req.path, false};
    }

    // The methods that answer this request: the methods whose routes
    // are registered with the spelling that request is matched against.
    std::vector<std::string> answering_methods(const Request& req) const {
        std::vector<std::string> methods;
        for (const auto& r : routes_) {
            if (std::find(methods.begin(), methods.end(), r.method) != methods.end()) {
                continue;
            }
            const Spelling spelling = spelling_for(req, r.method);
            for (const auto& s : routes_) {
                if (s.method == r.method && spelling_matches(s.path, spelling)) {
                    methods.push_back(r.method);
                    break;
                }
            }
        }
        return methods;
    }
    std::vector<Route> routes_;
};

// ---- HTTP server ---------------------------------------------------------

class Server {
public:
    // The worker pool is sized after the machine by default; a caller
    // (or a test) may ask for a specific number of workers. The
    // constructor is not explicit, so existing code that writes
    // `Server s = {};` keeps compiling.
    Server(std::size_t workers = 0)
        : pool_(workers ? workers
                        : std::max<std::size_t>(2, std::thread::hardware_concurrency())) {}

    Router& router() { return router_; }

    // The timeouts that bound one connection: how long a single read or
    // a single write may block, and how long the whole request may take.
    // They are settable so a test (or an application with different
    // needs) can use shorter values than the defaults.
    void set_timeouts(int recv_ms, int send_ms, int deadline_ms) {
        // A timeout of 0 means "no timeout" to the socket layer, which
        // would bring back the unbounded hang this setting exists to
        // prevent. Non-positive values keep the default instead.
        recv_timeout_ms_.store(recv_ms > 0 ? recv_ms : kRecvTimeoutMs);
        send_timeout_ms_.store(send_ms > 0 ? send_ms : kSendTimeoutMs);
        deadline_ms_.store(deadline_ms > 0 ? deadline_ms : kRequestDeadlineMs);
    }

    // The budget for writing a response. It starts when the write begins.
    void set_write_deadline(int ms) {
        write_deadline_ms_.store(ms > 0 ? ms : kWriteDeadlineMs);
    }

    // Bind to host:port and serve until stop() is called. Blocks the
    // current thread. Throws std::runtime_error on bind/listen failure.
    void run(const std::string& host, int port) {
        // A previous run() may have left an address and a port behind.
        // Clear both, so a run that fails before it binds does not report
        // the address or the port of an earlier, unrelated listener.
        {
            std::lock_guard<std::mutex> lock(bound_mutex_);
            bound_address_.clear();
        }
        bound_port_.store(0, std::memory_order_release);
        // The address is resolved before the socket is created: a host
        // that cannot be resolved must not leave a half-open socket
        // behind.
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(port);
        if (host.empty() || host == "0.0.0.0") {
            addr.sin_addr.s_addr = htonl(INADDR_ANY);
        } else {
            // Resolve the host instead of assuming it is a numeric IPv4
            // address. inet_pton() returns 0 for anything that is not a
            // literal address and leaves sin_addr at 0.0.0.0, so a host
            // name such as "localhost" would silently turn into a server
            // that listens on every interface while printing a loopback
            // URL. A host that cannot be resolved is an error, not a
            // reason to open the server up to the network.
            addrinfo hints{};
            hints.ai_family = AF_INET;
            hints.ai_socktype = SOCK_STREAM;
            addrinfo* resolved = nullptr;
            const std::string service = std::to_string(port);
            int rc = ::getaddrinfo(host.c_str(), service.c_str(), &hints, &resolved);
            if (rc != 0 || resolved == nullptr) {
                if (resolved) ::freeaddrinfo(resolved);
                throw std::runtime_error("cannot resolve host '" + host + "': " +
                                         ZYNTA_GAI_STRERROR(rc));
            }
            addr.sin_addr =
                reinterpret_cast<sockaddr_in*>(resolved->ai_addr)->sin_addr;
            ::freeaddrinfo(resolved);
        }

        const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
        if (fd < 0) throw std::runtime_error("socket() failed");

        int yes = 1;
        ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));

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
        // Remember the numeric address the server is bound to. When the
        // caller asked for a host name ("localhost") this is the address
        // that was really used, so a caller (or a test) can see that the
        // server did not fall back to 0.0.0.0.
        {
            char text[INET_ADDRSTRLEN] = {0};
            if (::inet_ntop(AF_INET, &bound.sin_addr, text, sizeof(text))) {
                std::lock_guard<std::mutex> lock(bound_mutex_);
                bound_address_ = text;
            }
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
                // A persistent accept error (EMFILE, ENFILE, ...) would
                // otherwise spin this thread at 100% CPU. Back off a
                // little and try again.
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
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

    // The numeric address the server is bound to (e.g. "127.0.0.1").
    std::string bound_address() const {
        std::lock_guard<std::mutex> lock(bound_mutex_);
        return bound_address_;
    }

private:
    // Whether the request that is being served is a HEAD request. A HEAD
    // response carries no content (RFC 9110 §9.3.2), and that includes
    // the body of an error response. Every request is served by exactly
    // one worker thread, so a thread-local flag is enough to tell the
    // error path (fail()) that the client asked for the headers only.
    static inline thread_local bool head_request_ = false;

    // Read until "\r\n\r\n" then the body. Single-shot requests; we
    // don't do HTTP keep-alive pipelining.
    //
    // The framing follows RFC 9112 §6: the request head is delimited by
    // CRLFCRLF and the body is delimited by Content-Length or by the
    // chunked transfer coding. Anything that does not fit that grammar is
    // answered with an error status instead of being silently
    // reinterpreted.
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
        // Tell the peer that the response is complete before the socket
        // goes away, so it sees the end of the message even if the close
        // turns into a reset.
        ::shutdown(cfd, ZYNTA_SHUT_WR);
        // Bytes the peer sent past the end of this message (this server
        // does not pipeline) would still be queued. Closing with unread
        // data pending makes the kernel send an RST, which would discard
        // the response we just wrote, so drain first.
        drain_socket(cfd, kDrainTimeoutMs);
        ZYNTA_CLOSESOCK(cfd);
    }

public:
    // Decode a chunked request body (RFC 9112 §7.1).
    //
    // The chunked framing is a sequence of chunks. A chunk starts with
    // its size in hexadecimal digits (optionally followed by chunk
    // extensions, which are ignored), then the chunk data of exactly
    // that many bytes, then a CRLF. The last chunk has the size zero;
    // it is followed by the trailer section and a final CRLF.
    //
    // `pending` holds the bytes that have arrived and have not been
    // consumed yet. `read_more` fills it with the bytes that follow and
    // returns 0 when it did, or the status to answer the client with
    // when no more bytes are available. The decoded body is written to
    // `out`.
    //
    // The data of a chunk is copied into `out` as it arrives instead of
    // being collected in `pending` first: the bytes are dropped from
    // the buffer as soon as they are decoded, so a body near the limit
    // is not resident twice - once as the raw bytes and once as the
    // decoded body.
    //
    // The decoder is a static function so that it can be driven
    // without a socket: the regression test feeds it the bytes of a
    // body itself.
    //
    // Returns 0 when the whole body was read. On failure it returns the
    // status to answer the client with and puts the reason in `detail`.
    template <typename ReadMore>
    static int read_chunked_body(std::string& pending, std::string& out,
                                  ReadMore&& read_more, std::string& detail) {
        // How much of `pending` was already consumed.
        std::size_t pos = 0;
        // How many bytes the trailer section takes. The section is
        // bounded like the head of the request.
        std::size_t trailer_bytes = 0;

        // Read one CRLF terminated line out of `pending`.
        auto read_line = [&](std::string& line) -> int {
            for (;;) {
                const std::size_t eol = pending.find("\r\n", pos);
                if (eol != std::string::npos) {
                    line.assign(pending, pos, eol - pos);
                    pos = eol + 2;
                    return 0;
                }
                if (pending.size() - pos > kMaxHeadBytes) {
                    detail = "malformed chunked body";
                    return 400;
                }
                const int st = read_more();
                if (st != 0) return st;
            }
        };

        for (;;) {
            std::string line;
            const int line_status = read_line(line);
            if (line_status != 0) return line_status;

            // The size of the chunk: 1*HEXDIG, then the chunk
            // extensions, which this server ignores (RFC 9112 §7.1.1).
            std::size_t hex_len = 0;
            while (hex_len < line.size() && hex_digit_value(line[hex_len]) >= 0) {
                ++hex_len;
            }
            if (hex_len == 0) {
                detail = "malformed chunk size";
                return 400;
            }
            // Whatever follows the size has to be a chunk extension
            // (RFC 9112 §7.1.1): the extension name is a token and
            // its value is a token or a quoted string. The extensions are
            // ignored, but a malformed one is refused: it is a framing
            // field and it has to be well formed.
            std::size_t rest_pos = hex_len;
            while (rest_pos < line.size() &&
                   (line[rest_pos] == ' ' || line[rest_pos] == '\t')) {
                ++rest_pos;
            }
            if (rest_pos < line.size() && line[rest_pos] != ';') {
                detail = "malformed chunk size";
                return 400;
            }
            if (!chunk_extensions_are_well_formed(line, rest_pos)) {
                detail = "malformed chunk extension";
                return 400;
            }
            std::uint64_t size = 0;
            for (std::size_t i = 0; i < hex_len; ++i) {
                const int digit = hex_digit_value(line[i]);
                if (size > (UINT64_MAX - static_cast<std::uint64_t>(digit)) / 16) {
                    detail = "malformed chunk size";
                    return 400;
                }
                size = size * 16 + static_cast<std::uint64_t>(digit);
            }
            if (size > kMaxBodyBytes) {
                detail = "request body too large";
                return 413;
            }
            if (size == 0) {
                // The last chunk: the trailer section follows, and it
                // ends with an empty line (RFC 9112 §7.1.2).
                for (;;) {
                    std::string field;
                    const int field_status = read_line(field);
                    if (field_status != 0) return field_status;
                    if (field.empty()) break;
                    const std::size_t colon = field.find(':');
                    if (colon == std::string::npos) {
                        detail = "malformed trailer field";
                        return 400;
                    }
                    const std::string name = ascii_lower(field.substr(0, colon));
                    if (!is_token(name)) {
                        detail = "malformed trailer field";
                        return 400;
                    }
                    // A field that is essential to the framing of the
                    // message must not be sent in the trailer section
                    // (RFC 9110 §6.5.1).
                    if (is_forbidden_trailer_field(name)) {
                        detail = "forbidden trailer field";
                        return 400;
                    }
                    // The value has to be a field value: no control
                    // character but a horizontal tab (RFC 9110 §5.5).
                    const std::string value = field.substr(colon + 1);
                    for (const char c : value) {
                        const unsigned char u = static_cast<unsigned char>(c);
                        if ((u < 0x20 && u != '\t') || u == 0x7f) {
                            detail = "malformed trailer field";
                            return 400;
                        }
                    }
                    trailer_bytes += field.size() + 2;
                    if (trailer_bytes > kMaxHeadBytes) {
                        detail = "trailer section too large";
                        return 400;
                    }
                }
                break;
            }
            // The chunk data, then the CRLF that ends the chunk.
            //
            // The data is copied into the decoded body as it arrives,
            // and the bytes that were copied are dropped from the
            // buffer: the raw bytes of a body near the limit are
            // therefore not resident next to the decoded body.
            std::size_t remaining = static_cast<std::size_t>(size);
            while (remaining > 0) {
                if (pending.size() == pos) {
                    // The buffer holds nothing that is left to read:
                    // the rest of the chunk has to be fetched.
                    const int st = read_more();
                    if (st != 0) return st;
                    continue;
                }
                const std::size_t available = pending.size() - pos;
                const std::size_t take =
                    available < remaining ? available : remaining;
                if (out.size() + take > kMaxBodyBytes) {
                    detail = "request body too large";
                    return 413;
                }
                out.append(pending, pos, take);
                pos += take;
                remaining -= take;
                // The decoded bytes are dropped from the buffer, so
                // that a body that is bigger than the buffer does not
                // grow it without bound.
                if (pos >= 64 * 1024) {
                    pending.erase(0, pos);
                    pos = 0;
                }
            }
            // The CRLF that ends the chunk.
            while (pending.size() - pos < 2) {
                const int st = read_more();
                if (st != 0) return st;
            }
            if (pending[pos] != '\r' || pending[pos + 1] != '\n') {
                detail = "malformed chunked body";
                return 400;
            }
            pos += 2;
            // The consumed bytes are dropped, so that a body that is
            // bigger than the buffer does not grow it without bound.
            if (pos > 0) {
                pending.erase(0, pos);
                pos = 0;
            }
        }
        return 0;
    }

private:
    // Read a chunked request body from the socket (RFC 9112 §7.1).
    //
    // The framing itself is decoded by read_chunked_body(); this method
    // only supplies the bytes that are read from the socket.
    int read_chunked_body_from_socket(int cfd, std::string& pending,
                                      std::string& out,
                                      std::chrono::steady_clock::time_point started,
                                      std::string& detail) {
        char chunk_buf[8192];
        // Read more bytes into `pending`.
        auto read_more = [&]() -> int {
            for (;;) {
                if (request_deadline_exceeded(started)) {
                    detail = "request body timeout";
                    return 408;
                }
                ssize_t n = ::recv(cfd, chunk_buf, sizeof(chunk_buf), 0);
                if (n < 0) {
                    if (ZYNTA_SOCK_ERR == ZYNTA_SOCK_EINTR) continue;
                    if (sock_timed_out()) {
                        detail = "request body timeout";
                        return 408;
                    }
                    detail = "request body truncated";
                    return 400;
                }
                if (n == 0) {
                    // The peer went away in the middle of the body: the
                    // message is incomplete and cannot be served.
                    detail = "request body truncated";
                    return 400;
                }
                pending.append(chunk_buf, static_cast<std::size_t>(n));
                return 0;
            }
        };
        return read_chunked_body(pending, out, read_more, detail);
    }

    void handle_client_request(int cfd) {
        configure_socket(cfd);
        // Every request is served by exactly one worker thread, so the
        // "is this a HEAD request?" fact can be kept in a thread-local
        // flag: the error path (fail()) has to know it even when the
        // request line was too broken to be parsed.
        head_request_ = false;

        std::string raw;
        char buf[8192];
        std::size_t head_end = std::string::npos;
        // The deadline of this request. SO_RCVTIMEO only limits a single
        // idle read; this bounds the whole request.
        const std::chrono::steady_clock::time_point started =
            std::chrono::steady_clock::now();
        // Read the head, bounded so a client cannot make us buffer
        // without limit.
        while (true) {
            head_end = raw.find("\r\n\r\n");
            if (head_end != std::string::npos) break;
            if (raw.size() > kMaxHeadBytes) {
                fail(cfd, 431, "request head too large");
                return;
            }
            if (request_deadline_exceeded(started)) {
                fail(cfd, 408, "request head timeout");
                return;
            }
            ssize_t n = ::recv(cfd, buf, sizeof(buf), 0);
            if (n < 0) {
                if (ZYNTA_SOCK_ERR == ZYNTA_SOCK_EINTR) continue;
                if (sock_timed_out()) {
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
            // The method is the first token of the request line, so it
            // is known as soon as the first bytes have arrived: a HEAD
            // request that is refused before the request line is parsed
            // is still answered without content.
            head_request_ = request_is_head(raw);
        }
        if (head_end > kMaxHeadBytes) {
            fail(cfd, 431, "request head too large");
            return;
        }
        std::string headers = raw.substr(0, head_end);
        std::string body = raw.substr(head_end + 4);
        // The method is the first token of the request line, and the
        // request line has arrived in full: a HEAD request is known
        // before the line is parsed, so even a request line that turns
        // out to be malformed is answered without content.
        head_request_ = request_is_head(raw);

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
        // The parsed method is authoritative: it is the token the rest
        // of the server works with. It also settles what the raw bytes
        // cannot: a method token that is not exactly "HEAD" -- another
        // method, or a malformed one -- is not a HEAD request, so it is
        // answered with content like any other request.
        head_request_ = (req.method == "HEAD");
        req.path = request_line.substr(sp1 + 1, sp2 - sp1 - 1);
        version = request_line.substr(sp2 + 1);
        if (!is_token(req.method) || req.path.empty()) {
            fail(cfd, 400, "malformed request line");
            return;
        }
        // The request target may not carry control characters
        // (RFC 9112 §3.2). Bytes above 0x7F are allowed: a client that
        // sends a raw UTF-8 path is talking to us in its own encoding,
        // and the handler gets the bytes as they arrived.
        for (char c : req.path) {
            const unsigned char u = static_cast<unsigned char>(c);
            if (u < 0x21 || u == 0x7F) {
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
            // A field value may not carry control characters (RFC 9110
            // §5.5). A raw CR or LF inside a value would let a peer
            // inject a field of its own into the response.
            for (char c : v) {
                const unsigned char u = static_cast<unsigned char>(c);
                if ((u < 0x20 && u != 0x09) || u == 0x7F) {
                    fail(cfd, 400, "malformed header field value");
                    return;
                }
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
                // The Host field carries a host and an optional port; a
                // space inside it means the request line was split
                // wrongly (RFC 9112 §3.2).
                if (v.find_first_of(" \t") != std::string::npos) {
                    fail(cfd, 400, "malformed Host header");
                    return;
                }
            } else if (lk == "transfer-encoding") {
                has_transfer_encoding = true;
            }
            // Repeated fields are combined per RFC 9110 §5.3: the first
            // spelling names the field, the values are joined. Cookie
            // fields use "; " (RFC 6265 §5.4), a second Content-Type is
            // ignored because a message must not carry more than one
            // (RFC 9110 §8.3). The framing-relevant fields (Content-Length,
            // Host, Transfer-Encoding) never reach this point twice.
            auto existing = req.headers.find(k);
            if (existing == req.headers.end()) {
                req.headers[k] = v;
            } else if (lk == "content-type") {
                // Keep the first one.
            } else if (lk == "cookie") {
                existing->second += "; " + v;
            } else {
                existing->second += ", " + v;
            }
        }

        // Split path and query
        auto q = req.path.find('?');
        if (q != std::string::npos) {
            req.query = req.path.substr(q + 1);
            req.path = req.path.substr(0, q);
        }
        // The query string stays raw: the handler gets it exactly as it
        // arrived. The path is percent-decoded, so that the route that
        // was registered with its literal spelling is the route the
        // request names ("/hello%20world" reaches "/hello world").
        // The path as it arrived stays available in raw_path.
        req.raw_path = req.path;
        std::string decoded_path;
        if (!percent_decode_path(req.path, decoded_path)) {
            fail(cfd, 400, "malformed request target");
            return;
        }
        // Decoding may not add a traversal the client did not send: the
        // raw path is the authority on the structure of the target.
        if (decoding_adds_a_traversal_segment(req.raw_path, decoded_path)) {
            fail(cfd, 400, "malformed request target");
            return;
        }
        req.path = decoded_path;

        // A HTTP/1.1 request must carry exactly one Host field
        // (RFC 9112 §3.2).
        if (version == "HTTP/1.1") {
            if (host_fields != 1) {
                fail(cfd, 400, "missing or duplicate Host header");
                return;
            }
        }

        // The expectations of the client (RFC 9110 §10.1.1). An
        // expectation the server cannot fulfil is refused with 417
        // (RFC 9110 §15.5.17), and it is refused before any body is
        // read: the answer to such a request is never "wait and see".
        //
        // A list that holds a 100-continue expectation the server can
        // fulfil is honoured: the interim response is owed for it
        // (RFC 9110 §10.1.1), and the members the server does not know
        // are ignored. A list that holds nothing the server can fulfil
        // is refused.
        auto expect = req.headers.find("Expect");
        const Expectations expectations =
            expect == req.headers.end() ? Expectations()
                                         : parse_expectations(expect->second);
        if (expectations.has_unknown && !expectations.can_continue) {
            fail(cfd, 417, "expectation cannot be fulfilled");
            return;
        }

        // Body framing (RFC 9112 §6.1 / §6.3).
        bool chunked = false;
        if (has_transfer_encoding) {
            // A request with both Transfer-Encoding and Content-Length is
            // a smuggling attempt and must be rejected (RFC 9112 §6.1).
            if (content_length_fields > 0) {
                fail(cfd, 400, "Transfer-Encoding with Content-Length");
                return;
            }
            // The transfer codings the client announced, in order
            // (RFC 9112 §6.1). The chunked coding has to be the last one
            // and it may not be applied twice (RFC 9112 §7.1).
            const std::string te_value = req.headers.find("Transfer-Encoding")->second;
            std::vector<std::string> codings;
            std::size_t te_pos = 0;
            while (te_pos <= te_value.size()) {
                const std::size_t comma = te_value.find(',', te_pos);
                codings.push_back(ascii_lower(trim_ows(te_value.substr(
                    te_pos, comma == std::string::npos ? std::string::npos
                                                       : comma - te_pos))));
                if (codings.back().empty()) {
                    fail(cfd, 400, "malformed Transfer-Encoding");
                    return;
                }
                if (comma == std::string::npos) break;
                te_pos = comma + 1;
            }
            std::size_t chunked_count = 0;
            for (const std::string& coding : codings) {
                // A coding may carry parameters ("coding" OWS ";" OWS
                // "parameter", RFC 9110 §10.1.1). The chunked coding
                // does not define any (RFC 9112 §7.1), so a parameterised
                // chunked is a malformed transfer coding and not an
                // unknown one.
                const std::size_t semi = coding.find(';');
                const std::string name = trim_ows(
                    semi == std::string::npos ? coding : coding.substr(0, semi));
                if (name == "chunked") {
                    if (semi != std::string::npos) {
                        fail(cfd, 400, "malformed Transfer-Encoding");
                        return;
                    }
                    ++chunked_count;
                }
            }
            if (chunked_count == 0) {
                // A transfer coding this server does not understand
                // (RFC 9112 §6.1).
                fail(cfd, 501, "Transfer-Encoding is not supported");
                return;
            }
            if (chunked_count > 1) {
                fail(cfd, 400, "chunked transfer coding applied more than once");
                return;
            }
            if (codings.back() != "chunked") {
                // The chunked coding has to be the last one: otherwise the
                // length of the body cannot be determined reliably
                // (RFC 9112 §6.3).
                fail(cfd, 400, "Transfer-Encoding does not end with chunked");
                return;
            }
            // A coding this server cannot decode sits in front of the
            // chunked one (RFC 9112 §6.1).
            for (const std::string& coding : codings) {
                if (coding != "chunked") {
                    fail(cfd, 501, "Transfer-Encoding is not supported");
                    return;
                }
            }
            if (version != "HTTP/1.1") {
                // The chunked coding is an HTTP/1.1 feature
                // (RFC 9112 §7.1).
                fail(cfd, 400, "chunked transfer coding requires HTTP/1.1");
                return;
            }
            chunked = true;
        }

        // A client that announced a body and waits for permission to send
        // it needs an interim response (RFC 9110 §10.1.1).
        //
        // The header carries a list of expectations (RFC 9110 §10.1.1);
        // the interim response is owed when the list holds a
        // 100-continue expectation, wherever it sits in the list.
        //
        // An HTTP/1.0 client gets no interim response: the expectation
        // is ignored there (RFC 9110 §10.1.1) and a 1xx response must
        // not be sent to such a client at all (RFC 9110 §15.2).
        const bool wants_continue =
            version == "HTTP/1.1" && expectations.can_continue;
        auto send_continue = [&]() {
            if (!wants_continue) return;
            static const char kContinue[] = "HTTP/1.1 100 Continue\r\n\r\n";
            // The interim response has its own small budget: it must go
            // out even when the request budget is nearly spent.
            send_all(cfd, kContinue, sizeof(kContinue) - 1,
                     std::chrono::steady_clock::now(),
                     send_timeout_ms_.load());
        };

        if (chunked) {
            // The body is framed with the chunked transfer coding
            // (RFC 9112 §7.1).
            send_continue();
            std::string decoded;
            std::string detail;
            const int st = read_chunked_body_from_socket(cfd, body, decoded,
                                                         started, detail);
            if (st != 0) {
                fail(cfd, st, detail);
                return;
            }
            body = std::move(decoded);
        }

        std::uint64_t want = 0;
        if (!chunked && content_length_fields > 0) {
            if (!parse_content_length(content_length_value, want)) {
                fail(cfd, 400, "invalid Content-Length");
                return;
            }
            if (want > kMaxBodyBytes) {
                fail(cfd, 413, "request body too large");
                return;
            }
            send_continue();
            while (body.size() < want) {
                if (request_deadline_exceeded(started)) {
                    fail(cfd, 408, "request body timeout");
                    return;
                }
                ssize_t n = ::recv(cfd, buf, sizeof(buf), 0);
                if (n < 0) {
                    if (ZYNTA_SOCK_ERR == ZYNTA_SOCK_EINTR) continue;
                    if (sock_timed_out()) {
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
        } else if (!chunked && !body.empty()) {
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
                // A body that claims to be JSON but cannot be parsed is a
                // malformed request, not an empty one. Swallowing the
                // parse error and handing the handler a null body made
                // the server answer 200 to a request whose body was
                // broken: the handler ran on data the client never sent
                // and the client never learned that its body was wrong.
                // The request is rejected here, before it reaches the
                // router, with the 400 that a malformed request gets.
                try {
                    req.json_body = json_parse(req.body);
                } catch (const std::exception& e) {
                    // The parser quotes the offending token in its
                    // message, so the message can carry raw bytes the
                    // client sent. The answer is JSON text and JSON text
                    // is UTF-8, so the bytes are made valid before they
                    // go into the response.
                    fail(cfd, 400,
                         utf8_sanitize(std::string("malformed JSON body: ") +
                                       e.what()));
                    return;
                } catch (...) {
                    fail(cfd, 400, "malformed JSON body");
                    return;
                }
            }
        }

        // Dispatch
        Response res;
        router_.dispatch(req, res);

        // A status code that cannot be the final status of a response
        // cannot be put on the wire: "HTTP/1.1 0 Unknown" or "HTTP/1.1
        // 999 Unknown" is not a status line any client can parse, and the
        // client would see a broken response instead of the error the
        // handler meant to report. A 1xx code cannot either: RFC 9110
        // §15 makes those interim, and a client waits for a final
        // response, so a 1xx status line as the only answer leaves the
        // client hanging. Such a code is a bug in the handler, so the
        // server answers 500 and says what was wrong.
        if (res.status < 200 || res.status > 599) {
            Response bad;
            bad.status = 500;
            bad.reason = http_reason_phrase(500);
            bad.headers["Content-Type"] = "application/json";
            bad.body = json_stringify(
                Value::make_dict({
                    {"error", Value::make_string(
                        "handler returned an invalid HTTP status code: " +
                        std::to_string(res.status))},
                }),
                JsonStyle::Compact);
            res = bad;
        }

        // Serialize response
        std::ostringstream out;
        out << "HTTP/1.1 " << res.status << " "
            << (res.reason.empty() ? http_reason_phrase(res.status) : res.reason)
            << "\r\n";
        for (const auto& [k, v] : res.headers) {
            // The server states the real length of the body and always
            // closes the connection. A handler-supplied Content-Length
            // would contradict the body (and, because the header map is
            // case-insensitive, could even suppress the field), so it is
            // dropped here instead of being echoed back.
            const std::string lk = ascii_lower(k);
            if (lk == "content-length" || lk == "connection") continue;
            out << k << ": " << v << "\r\n";
        }
        // A response that must not carry a body (1xx, 204, 304) states no
        // length and carries no body (RFC 9110 §15).
        const bool body_allowed = !(res.status >= 100 && res.status < 200) &&
                                  res.status != 204 && res.status != 304;
        if (body_allowed) {
            out << "Content-Length: " << res.body.size() << "\r\n";
        }
        out << "Connection: close\r\n";
        out << "\r\n";
        // A HEAD response is the GET response without its content
        // (RFC 9110 §9.3.2): "The server MUST NOT send content in the
        // response to a HEAD request." The header fields stay, so the
        // client sees the same Content-Length the GET would have
        // carried, and only the bytes of the body are left out.
        //
        // The flag is used here and not req.method, so that the normal
        // response and the error response agree on what a HEAD request
        // is: one source of truth for both.
        if (body_allowed && !head_request_) out << res.body;
        std::string raw_out = out.str();
        // The write has its own budget, and it starts now: a handler
        // that took a long time must still get its answer, while a peer
        // that cannot keep up with the transfer is disconnected instead
        // of pinning this worker.
        send_all(cfd, raw_out.data(), raw_out.size(),
                 std::chrono::steady_clock::now(), write_deadline_ms_.load());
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
        out << "\r\n";
        // A HEAD request never gets content back (RFC 9110 §9.3.2), not
        // even in an error response: the headers describe the error, the
        // content is left out.
        if (!head_request_) out << res.body;
        std::string raw_out = out.str();
        // The error response is small; the send timeout is enough to
        // bound the write when the peer does not read at all.
        send_all(cfd, raw_out.data(), raw_out.size(),
                 std::chrono::steady_clock::now(), send_timeout_ms_.load());
    }

    // Give the connection a receive deadline so a client that stalls
    // mid-request cannot pin a worker thread forever, and a send
    // deadline so a client that never reads its response cannot pin a
    // worker thread either.
    void configure_socket(int cfd) {
#ifdef _WIN32
        const DWORD tv = static_cast<DWORD>(recv_timeout_ms_.load());
        ::setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO,
                     reinterpret_cast<const char*>(&tv), sizeof(tv));
        // The send timeout may not be longer than the write budget: the
        // budget is only checked between two blocking sends, so a longer
        // send timeout would hold the worker past the budget.
        const DWORD stv = static_cast<DWORD>(
            std::min(send_timeout_ms_.load(), write_deadline_ms_.load()));
        ::setsockopt(cfd, SOL_SOCKET, SO_SNDTIMEO,
                     reinterpret_cast<const char*>(&stv), sizeof(stv));
#else
        // Read each timeout once: a concurrent set_timeouts() must not
        // mix the seconds of one value with the microseconds of another.
        const int recv_ms = recv_timeout_ms_.load();
        // The send timeout may not be longer than the write budget: the
        // budget is only checked between two blocking sends, so a longer
        // send timeout would hold the worker past the budget.
        const int send_ms = std::min(send_timeout_ms_.load(),
                                     write_deadline_ms_.load());
        struct timeval tv;
        tv.tv_sec = recv_ms / 1000;
        tv.tv_usec = (recv_ms % 1000) * 1000;
        ::setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        struct timeval stv;
        stv.tv_sec = send_ms / 1000;
        stv.tv_usec = (send_ms % 1000) * 1000;
        ::setsockopt(cfd, SOL_SOCKET, SO_SNDTIMEO, &stv, sizeof(stv));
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
    static void drain_socket(int cfd, int max_ms) {
        const auto deadline =
            std::chrono::steady_clock::now() + std::chrono::milliseconds(max_ms);
        char scratch[4096];
        std::size_t drained = 0;
        while (drained < kMaxDrainBytes) {
            if (std::chrono::steady_clock::now() > deadline) break;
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
            drained += static_cast<std::size_t>(n);
        }
    }

    // Write the whole buffer, retrying on partial writes and EINTR.
    //
    // The deadline bounds the whole write, not just one call: a peer that
    // reads slowly but keeps making progress would otherwise keep this
    // worker busy for the whole transfer and wedge the server. Returns
    // false when the response could not be delivered; the caller then
    // closes the connection instead of pinning the worker.
    bool send_all(int cfd, const char* data, std::size_t len,
                  std::chrono::steady_clock::time_point started,
                  int deadline_ms) {
        std::size_t sent = 0;
        while (sent < len) {
            const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                                     std::chrono::steady_clock::now() - started)
                                     .count();
            if (elapsed > deadline_ms) return false;
            ssize_t n = ::send(cfd, data + sent, len - sent, ZYNTA_SEND_FLAGS);
            if (n < 0) {
                if (ZYNTA_SOCK_ERR == ZYNTA_SOCK_EINTR) continue;
                if (sock_timed_out()) {
                    // The peer is not reading fast enough. Keep waiting
                    // for it until the deadline is reached.
                    continue;
                }
                return false;
            }
            if (n == 0) return false;
            sent += static_cast<std::size_t>(n);
        }
        return true;
    }

    // Has this request been running longer than the deadline allows?
    bool request_deadline_exceeded(
            std::chrono::steady_clock::time_point started) const {
        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                                 std::chrono::steady_clock::now() - started)
                                 .count();
        return elapsed > deadline_ms_.load();
    }

    // The timeouts are read by the worker threads, so they are atomic:
    // set_timeouts() may be called while the server is already running.
    std::atomic<int> recv_timeout_ms_{kRecvTimeoutMs};
    std::atomic<int> send_timeout_ms_{kSendTimeoutMs};
    std::atomic<int> deadline_ms_{kRequestDeadlineMs};
    std::atomic<int> write_deadline_ms_{kWriteDeadlineMs};
    std::atomic<int> bound_port_{0};
    mutable std::mutex bound_mutex_;
    std::string bound_address_;
    std::atomic<bool> stop_{false};
    Router router_;
    WorkerPool pool_;
};

} // namespace zynta
