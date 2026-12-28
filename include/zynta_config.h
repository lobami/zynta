// =============================================================================
// zynta_config.h — the reader for a project's zynta.toml
// =============================================================================
// A zynta.toml file describes how a project runs: which address the dev
// server binds to and which database it talks to. The file uses the subset
// of TOML that a project file actually needs:
//
//     [project]
//     name = "demo"
//
//     [server]
//     host = "127.0.0.1"
//     port = 8080
//
//     [db]
//     url = "sqlite://./demo.db"
//
// The parser is deliberately small and strict: a value that cannot be
// understood is a hard error with the line number, never a silently
// ignored setting. A config file that is ignored is worse than one that
// refuses to load, because the server then binds to an address the user
// did not ask for.
//
// Header-only on purpose: the CLI and the unit test both use it and the
// file is small enough that a separate translation unit would only add
// Makefile churn.

#ifndef ZYNTA_CONFIG_H
#define ZYNTA_CONFIG_H

#include <cctype>
#include <cstdlib>
#include <set>
#include <string>
#include <utility>

namespace zynta {

// One parsed `key = value` pair.
struct ConfigValue {
    std::string text;      // the value with the quotes stripped
    bool quoted = false;   // true when the value was written as a string
    bool numeric = false;  // true when the value is a plain integer
    bool overflow = false; // true when the digits do not fit in a long long
    long long integer = 0;
};

// The [server] section: the address the dev server binds to.
struct ServerConfig {
    bool has_host = false;
    std::string host;
    bool has_port = false;
    int port = 0;
};

// The [db] section: the database the app talks to.
struct DbConfig {
    bool has_url = false;
    std::string url;
};

// Everything a zynta.toml can currently say.
struct Config {
    ServerConfig server;
    DbConfig db;
};

// The outcome of a parse: ok == false means the file was rejected and
// message explains why (it always carries the line number).
struct ConfigResult {
    bool ok = true;
    std::string message;
};

// Trim the ASCII whitespace at both ends of a string.
inline std::string trim(const std::string& s) {
    std::size_t b = 0;
    std::size_t e = s.size();
    while (b < e && std::isspace(static_cast<unsigned char>(s[b]))) ++b;
    while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) --e;
    return s.substr(b, e - b);
}

// True when the line is a section header this reader understands: a bare
// name in brackets, like "[server]". The name may hold letters, digits,
// '_', '-' and '.'; everything else (a quoted name, a nested bracket, an
// array of tables) is rejected, because a header that is not understood
// would silently take the settings under it with it.
inline bool is_bare_section_header(const std::string& line) {
    if (line.size() < 3 || line.front() != '[' || line.back() != ']') {
        return false;
    }
    const std::string name = trim(line.substr(1, line.size() - 2));
    if (name.empty()) return false;
    // A dot separates the parts of a dotted name ("a.b" is a section of
    // its own), so it is allowed inside the name - but not at either end,
    // where it would name an empty part.
    if (name.front() == '.' || name.back() == '.') return false;
    for (char c : name) {
        const bool ok = std::isalnum(static_cast<unsigned char>(c)) ||
                        c == '_' || c == '-' || c == '.';
        if (!ok) return false;
    }
    return true;
}

// Strip a trailing `# comment` from a line. A `#` inside a quoted string
// is not a comment, so the quotes are honoured while scanning.
inline std::string strip_comment(const std::string& line) {
    bool in_single = false;
    bool in_double = false;
    for (std::size_t i = 0; i < line.size(); ++i) {
        char c = line[i];
        if (c == '\'' && !in_double) in_single = !in_single;
        else if (c == '"' && !in_single) in_double = !in_double;
        else if (c == '#' && !in_single && !in_double) return line.substr(0, i);
    }
    return line;
}

// True when the text is a plain (optionally signed) integer. A number that
// does not fit in a long long is reported through `overflow` instead of
// being mistaken for a word: the caller can then say "out of range"
// rather than "not a number".
inline bool parse_integer(const std::string& text, long long* out,
                           bool* overflow = nullptr) {
    if (overflow) *overflow = false;
    if (text.empty()) return false;
    std::size_t i = 0;
    bool negative = false;
    if (text[0] == '+' || text[0] == '-') {
        negative = text[0] == '-';
        i = 1;
    }
    if (i >= text.size()) return false;
    long long value = 0;
    for (; i < text.size(); ++i) {
        if (!std::isdigit(static_cast<unsigned char>(text[i]))) return false;
        const int digit = text[i] - '0';
        // Guard the multiplication: without it a long run of digits would
        // overflow the signed range and wrap around.
        if (value > (9223372036854775807LL - digit) / 10) {
            if (overflow) *overflow = true;
            return false;
        }
        value = value * 10 + digit;
    }
    *out = negative ? -value : value;
    return true;
}

// Parse the value of a key into a ConfigValue.
inline bool parse_value(const std::string& raw, ConfigValue* out,
                        std::string* err) {
    std::string v = trim(raw);
    if (v.empty()) {
        *err = "missing value";
        return false;
    }
    if (v.size() >= 2 && v.front() == '"' && v.back() == '"') {
        out->quoted = true;
        out->text = v.substr(1, v.size() - 2);
        return true;
    }
    if (v.size() >= 2 && v.front() == '\'' && v.back() == '\'') {
        out->quoted = true;
        out->text = v.substr(1, v.size() - 2);
        return true;
    }
    if (v.front() == '"' || v.front() == '\'') {
        *err = "unterminated string";
        return false;
    }
    long long number = 0;
    bool overflow = false;
    if (parse_integer(v, &number, &overflow)) {
        out->numeric = true;
        out->integer = number;
        out->text = v;
        return true;
    }
    if (overflow) {
        // The text is a number, just a far too large one. Reporting it as
        // a word would send the user looking for a typo instead of for the
        // value that does not fit.
        out->numeric = true;
        out->overflow = true;
        out->text = v;
        return true;
    }
    // A bare word: a boolean or a plain string such as a database URL.
    out->text = v;
    return true;
}

// Parse the contents of a zynta.toml file.
//
// On success *out holds the settings the file declares. Unknown sections
// and unknown keys are accepted and ignored, so a newer project file
// still loads on an older CLI; malformed lines are rejected.
inline ConfigResult parse_config(const std::string& text, Config* out) {
    ConfigResult result;
    std::string section;
    // The keys already defined, as (section, key) pairs. The pairs are
    // compared as pairs, not as a joined "section.key" string: joining
    // them would make "[a] b.c" and "[a.b] c" look like the same key.
    std::set<std::pair<std::string, std::string>> seen_keys;

    std::size_t pos = 0;
    int line_no = 0;
    while (pos <= text.size()) {
        std::size_t nl = text.find('\n', pos);
        std::string raw = text.substr(pos, nl == std::string::npos ? std::string::npos
                                                                  : nl - pos);
        ++line_no;
        std::string line = trim(strip_comment(raw));

        if (!line.empty()) {
            if (line.front() == '[') {
                // A section header is a bare name in brackets: "[server]".
                // Anything else - an array of tables ("[[server]]"), a
                // quoted name ("["server"]"), a stray bracket
                // ("[server]]", "[server][db]") - is not part of the
                // subset this reader supports. Silently treating such a
                // header as an unknown section would drop every setting
                // under it, and the server would then serve on an
                // address the file never asked for. So the whole header
                // is checked, not just its first and last character.
                if (!is_bare_section_header(line)) {
                    result.ok = false;
                    result.message = "line " + std::to_string(line_no) +
                                     ": malformed section header";
                    return result;
                }
                section = trim(line.substr(1, line.size() - 2));
                if (section.empty()) {
                    result.ok = false;
                    result.message = "line " + std::to_string(line_no) +
                                     ": empty section name";
                    return result;
                }
            } else {
                std::size_t eq = line.find('=');
                if (eq == std::string::npos) {
                    result.ok = false;
                    result.message = "line " + std::to_string(line_no) +
                                     ": expected 'key = value'";
                    return result;
                }
                std::string key = trim(line.substr(0, eq));
                if (key.empty()) {
                    result.ok = false;
                    result.message = "line " + std::to_string(line_no) +
                                     ": empty key";
                    return result;
                }
                std::string full_key = section.empty() ? key : section + "." + key;
                if (!seen_keys.insert(std::make_pair(section, key)).second) {
                    result.ok = false;
                    result.message = "line " + std::to_string(line_no) +
                                     ": duplicate key '" + full_key + "'";
                    return result;
                }
                ConfigValue value;
                std::string err;
                if (!parse_value(line.substr(eq + 1), &value, &err)) {
                    result.ok = false;
                    result.message = "line " + std::to_string(line_no) +
                                     ": " + key + ": " + err;
                    return result;
                }

                if (section == "server" && key == "host") {
                    out->server.has_host = true;
                    out->server.host = value.text;
                } else if (section == "server" && key == "port") {
                    long long port = 0;
                    if (!value.numeric) {
                        result.ok = false;
                        result.message = "line " + std::to_string(line_no) +
                                         ": server.port must be a number, got '" +
                                         value.text + "'";
                        return result;
                    }
                    if (value.overflow) {
                        result.ok = false;
                        result.message = "line " + std::to_string(line_no) +
                                         ": server.port must be between 0 and 65535, got '" +
                                         value.text + "'";
                        return result;
                    }
                    if (!parse_integer(value.text, &port)) {
                        result.ok = false;
                        result.message = "line " + std::to_string(line_no) +
                                         ": server.port must be a number, got '" +
                                         value.text + "'";
                        return result;
                    }
                    if (port < 0 || port > 65535) {
                        result.ok = false;
                        result.message = "line " + std::to_string(line_no) +
                                         ": server.port must be between 0 and 65535, got " +
                                         std::to_string(port);
                        return result;
                    }
                    out->server.has_port = true;
                    out->server.port = static_cast<int>(port);
                } else if (section == "db" && key == "url") {
                    out->db.has_url = true;
                    out->db.url = value.text;
                }
            }
        }

        if (nl == std::string::npos) break;
        pos = nl + 1;
    }

    return result;
}

}  // namespace zynta

#endif  // ZYNTA_CONFIG_H
