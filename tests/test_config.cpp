// =============================================================================
// zynta_config — unit tests for the zynta.toml reader
// =============================================================================
// The project file decides which address the dev server binds to and which
// database the app talks to. These tests pin the parser contract:
// a valid file yields the settings it declares, and a malformed file is
// rejected with a message that names the offending line instead of being
// silently ignored.

#include <cstdio>
#include <string>

#include "zynta_config.h"

static int failures = 0;

static void check(bool cond, const std::string& what) {
    if (!cond) {
        std::printf("FAIL: %s\n", what.c_str());
        ++failures;
    }
}

static void check_eq(const std::string& got, const std::string& want,
                     const std::string& what) {
    if (got != want) {
        std::printf("FAIL: %s (got '%s', want '%s')\n", what.c_str(),
                    got.c_str(), want.c_str());
        ++failures;
    }
}



int main() {
    // 1. A complete project file.
    {
        zynta::Config cfg;
        zynta::ConfigResult res = zynta::parse_config(
            "# demo project\n"
            "[project]\n"
            "name = \"demo\"\n"
            "\n"
            "[server]\n"
            "host = \"127.0.0.1\"\n"
            "port = 8123\n"
            "\n"
            "[db]\n"
            "url = \"sqlite://./demo.db\"\n",
            &cfg);
        check(res.ok, "a valid project file is accepted: " + res.message);
        check(cfg.server.has_host && cfg.server.host == "127.0.0.1",
              "server.host is read");
        check(cfg.server.has_port && cfg.server.port == 8123,
              "server.port is read");
        check(cfg.db.has_url && cfg.db.url == "sqlite://./demo.db",
              "db.url is read");
    }

    // 2. Comments, blank lines and unknown keys are ignored; a bare value
    //    (a URL without quotes) is accepted.
    {
        zynta::Config cfg;
        zynta::ConfigResult res = zynta::parse_config(
            "[server]\n"
            "port = 9000 # the dev port\n"
            "unknown = \"ignored\"\n"
            "\n"
            "[db]\n"
            "url = sqlite://./x.db\n",
            &cfg);
        check(res.ok, "comments and unknown keys are tolerated: " + res.message);
        check(cfg.server.has_port && cfg.server.port == 9000,
              "a trailing comment does not break the value");
        check(cfg.db.has_url && cfg.db.url == "sqlite://./x.db",
              "a bare URL is read as a string");
    }

    // 3. A port that is not a number is rejected with the line number.
    {
        zynta::Config cfg;
        zynta::ConfigResult res = zynta::parse_config(
            "[server]\n"
            "port = eighty\n",
            &cfg);
        check(!res.ok, "a non numeric port is rejected");
        check(res.message.find("server.port") != std::string::npos,
              "the error names server.port: " + res.message);
        check(res.message.find("line 2") != std::string::npos,
              "the error names the line: " + res.message);
    }

    // 4. A port outside the valid range is rejected.
    {
        zynta::Config cfg;
        zynta::ConfigResult res = zynta::parse_config(
            "[server]\n"
            "port = 70000\n",
            &cfg);
        check(!res.ok, "a port above 65535 is rejected");
        check(res.message.find("65535") != std::string::npos,
              "the error states the valid range: " + res.message);
    }

    // 5. A line that is not `key = value` is rejected.
    {
        zynta::Config cfg;
        zynta::ConfigResult res = zynta::parse_config(
            "[server]\n"
            "port 8080\n",
            &cfg);
        check(!res.ok, "a malformed assignment is rejected");
        check(res.message.find("line 2") != std::string::npos,
              "the error names the line: " + res.message);
    }

    // 6. The same key twice is a mistake, not a silent override.
    {
        zynta::Config cfg;
        zynta::ConfigResult res = zynta::parse_config(
            "[server]\n"
            "port = 8080\n"
            "port = 9090\n",
            &cfg);
        check(!res.ok, "a duplicate key is rejected");
        check(res.message.find("duplicate") != std::string::npos,
              "the error says the key is duplicated: " + res.message);
    }

    // 7. A section header without a closing bracket is rejected.
    {
        zynta::Config cfg;
        zynta::ConfigResult res = zynta::parse_config("[server\nport = 1\n", &cfg);
        check(!res.ok, "a malformed section header is rejected");
    }

    // 8. An empty file is valid and declares nothing.
    {
        zynta::Config cfg;
        zynta::ConfigResult res = zynta::parse_config("", &cfg);
        check(res.ok, "an empty file is accepted: " + res.message);
        check(!cfg.server.has_port && !cfg.server.has_host && !cfg.db.has_url,
              "an empty file declares no settings");
    }

    // 9. Two different keys must not look like the same key. The reader
    //    used to compare the keys as the joined string "section.key", so
    //    "[a] b.c" and "[a.b] c" collided and a valid file was rejected.
    {
        zynta::Config cfg;
        zynta::ConfigResult res = zynta::parse_config(
            "[a]\nb.c = 1\n[a.b]\nc = 2\n",
            &cfg);
        check(res.ok,
              "a dotted key and a nested section are different keys: " +
                  res.message);
    }
    {
        zynta::Config cfg;
        zynta::ConfigResult res = zynta::parse_config(
            "db.url = 1\n[db]\nurl = 2\n",
            &cfg);
        check(res.ok,
              "a top level dotted key and a section key are different keys: " +
                  res.message);
    }

    // 10. A header the reader does not support is a loud error. Treating
    //     "[[server]]" as an unknown section would drop every setting
    //     under it, and the server would then bind to an address the file
    //     never asked for.
    {
        zynta::Config cfg;
        zynta::ConfigResult res = zynta::parse_config(
            "[[server]]\nport = 8080\n",
            &cfg);
        check(!res.ok, "an array of tables header is rejected");
        check(res.message.find("line 1") != std::string::npos,
              "the error names the line: " + res.message);
    }
    {
        zynta::Config cfg;
        zynta::ConfigResult res = zynta::parse_config(
            "[\"server\"]\nport = 8080\n",
            &cfg);
        check(!res.ok, "a quoted section header is rejected");
    }
    // The interior of the header has to be checked as well, not only its
    // first and last character: "[server]]" and "[server][db]" would
    // otherwise be taken as an unknown section, and every setting under
    // them would be dropped - the server would then bind an address the
    // file never asked for.
    {
        zynta::Config cfg;
        zynta::ConfigResult res = zynta::parse_config(
            "[server]]\nport = 18921\n",
            &cfg);
        check(!res.ok, "a header with a stray bracket is rejected");
        check(res.message.find("line 1") != std::string::npos,
              "the error names the line: " + res.message);
    }
    {
        zynta::Config cfg;
        zynta::ConfigResult res = zynta::parse_config(
            "[server][db]\nport = 18921\n",
            &cfg);
        check(!res.ok, "a header with two sections is rejected");
    }
    {
        zynta::Config cfg;
        zynta::ConfigResult res = zynta::parse_config(
            "[server.]\nport = 18921\n",
            &cfg);
        check(!res.ok, "a header with a trailing dot is rejected");
    }
    // A header that is a bare name is fine, including one with a dot in
    // it (the section "a.b" is a section of its own).
    {
        zynta::Config cfg;
        zynta::ConfigResult res = zynta::parse_config(
            "[a.b]\nc = 2\n",
            &cfg);
        check(res.ok, "a dotted section name is accepted: " + res.message);
    }

    // 11. A port that is far too large is out of range, not "not a
    //     number": the user has to look at the value, not for a typo.
    {
        zynta::Config cfg;
        zynta::ConfigResult res = zynta::parse_config(
            "[server]\nport = 99999999999999999999\n",
            &cfg);
        check(!res.ok, "a port beyond the range of a number is rejected");
        check(res.message.find("65535") != std::string::npos,
              "the error states the valid range: " + res.message);
    }

    if (failures == 0) {
        std::printf("zynta_config tests: ok\n");
        return 0;
    }
    std::printf("zynta_config tests: %d failure(s)\n", failures);
    return 1;
}
