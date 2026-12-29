// =============================================================================
// zynta CLI
// =============================================================================
// Small command-line tool that does the user-facing side of the framework:
//   * zynta new <name>   — scaffold a new project
//   * zynta dev          — run the local dev server
//   * zynta build        — compile the project to a native binary
//   * zynta help         — show all commands
//
// The CLI does not link against libzynta; it just templates a directory
// and shells out to `novis zynta-serve` for `zynta dev`.

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <sstream>
#include <string>
#include <vector>

#ifdef _WIN32
#include <process.h>
#else
#include <sys/wait.h>
#endif

#include "zynta_config.h"

namespace fs = std::filesystem;

namespace {

// die() never returns, so the compiler knows a function that ends
// with a call to it has no missing return.
[[noreturn]] void die(const std::string& msg) {
    std::fprintf(stderr, "\033[1;31merror:\033[0m %s\n", msg.c_str());
    std::exit(1);
}

void say(const std::string& msg) {
    std::printf("\033[1;34m==>\033[0m %s\n", msg.c_str());
}

std::string read_template(const std::string& path) {
    std::ifstream f(path);
    if (!f) die("missing template: " + path);
    std::stringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

void write_file(const fs::path& path, const std::string& body) {
    fs::create_directories(path.parent_path());
    std::ofstream f(path);
    if (!f) die("cannot write " + path.string());
    f << body;
}

// The exit code of a child that was waited for. std::system() hands
// back the wait status, whose low byte holds the exit code and whose next
// byte holds the signal; taking the status as an int would report a failed
// server as a success (exit 0), which is exactly the failure a command
// like this should surface.
int exit_status_of(int status) {
#ifdef _WIN32
    return status & 0xff;
#else
    if (WIFEXITED(status)) return WEXITSTATUS(status);
    if (WIFSIGNALED(status)) return 128 + WTERMSIG(status);
    return status;
#endif
}

// Set an environment variable for this process (and therefore for the
// `novis` child we spawn). putenv() does not copy the string, so the
// storage has to outlive the call and must never be moved afterwards:
// a deque keeps the address of an element stable, and each name is only
// ever written once, so the pointer putenv() keeps stays valid.
void set_env(const std::string& name, const std::string& value) {
    static std::deque<std::string> slots;
    slots.push_back(name + "=" + value);
    putenv(&slots.back()[0]);
}

std::string read_file(const fs::path& path) {
    std::ifstream f(path);
    if (!f) die("cannot read " + path.string());
    std::stringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

// Render a template by replacing {{var}} placeholders. Keep it simple —
// no escaping, no conditionals, no loops. Templates live next to the
// zynta binary in ../templates/<name>.tpl (relative to the zynta
// source root). The installer symlinks the binary; the templates are
// discovered at runtime via ZYNTA_TEMPLATES or the binary's location.
std::string render(const std::string& body, const std::map<std::string, std::string>& vars) {
    std::string out;
    out.reserve(body.size());
    std::size_t i = 0;
    while (i < body.size()) {
        if (i + 1 < body.size() && body[i] == '{' && body[i+1] == '{') {
            auto j = body.find("}}", i + 2);
            if (j == std::string::npos) { out += body[i++]; continue; }
            std::string key = body.substr(i + 2, j - (i + 2));
            auto it = vars.find(key);
            if (it != vars.end()) out += it->second;
            else out += "{{" + key + "}}";
            i = j + 2;
        } else {
            out += body[i++];
        }
    }
    return out;
}

// Module-level: the path of the running binary, set in main(). We keep
// it as a static so template_dir() can find templates relative to the
// binary location (useful for both the source-tree dev case and the
// installed case where zynta lives in <prefix>/bin/ and templates in
// <prefix>/share/zynta/templates/).
static fs::path g_argv0;

fs::path template_dir() {
    if (const char* t = std::getenv("ZYNTA_TEMPLATES")) return t;
    // Search order:
    //   1. ZYNTA_HOME/share/zynta/templates (set by the installer)
    //   2. /usr/local/share/zynta/templates (Homebrew x86_64)
    //   3. /opt/homebrew/share/zynta/templates (Homebrew arm64)
    //   4. argv[0]'s parent_path().parent_path()/templates (dev-mode
    //      when running `./bin/zynta` from the source tree)
    //   5. argv[0]'s parent_path().parent_path()/share/zynta/templates
    //      (running from a `bin/` install)
    auto try_candidates = [](const fs::path& argv0) -> fs::path {
        if (const char* h = std::getenv("ZYNTA_HOME")) {
            fs::path cand = fs::path(h) / "share" / "zynta" / "templates";
            if (fs::exists(cand)) return cand;
        }
        for (const auto& base : {
                fs::path("/usr/local/share/zynta/templates"),
                fs::path("/opt/homebrew/share/zynta/templates"),
        }) {
            if (fs::exists(base)) return base;
        }
        // argv[0] is the path the user invoked (e.g. "./bin/zynta" or
        // "/usr/local/bin/zynta"). The templates live in
        // <argv0-parent>/../templates for dev-mode or
        // <argv0-parent>/../share/zynta/templates for install-mode.
        if (!argv0.empty()) {
            fs::path me = fs::absolute(argv0);
            // strip the binary name + bin/ prefix
            fs::path root = me.parent_path().parent_path();
            fs::path dev_t = root / "templates";
            if (fs::exists(dev_t)) return dev_t;
            fs::path inst_t = root / "share" / "zynta" / "templates";
            if (fs::exists(inst_t)) return inst_t;
        }
        return fs::path();
    };
    fs::path p = try_candidates(g_argv0);
    if (!p.empty()) return p;
    die("could not locate templates dir; set ZYNTA_TEMPLATES=/path/to/templates or ZYNTA_HOME=/path/to/zynta/install");
}

int cmd_new(int argc, char** argv) {
    if (argc < 1) die("usage: zynta new <name> [--db=sqlite|postgres|mysql]");
    std::string name = argv[0];
    std::string db = "sqlite";
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a.rfind("--db=", 0) == 0) db = a.substr(5);
        else if (a == "--help" || a == "-h") {
            std::printf("usage: zynta new <name> [--db=sqlite|postgres|mysql]\n");
            return 0;
        } else {
            die("unknown flag: " + a);
        }
    }
    fs::path target = name;
    if (fs::exists(target)) die("directory already exists: " + name);

    std::map<std::string, std::string> vars{
        {"name", name},
        {"db", db},
        {"db_url", db == "sqlite" ? "sqlite://./" + name + ".db"
                  : db == "postgres" ? "postgresql://user:pass@localhost:5432/" + name
                  : "mysql://user:pass@localhost:3306/" + name},
    };

    fs::path td = template_dir();
    say("scaffolding project '" + name + "' in ./" + name);
    fs::create_directories(target);

    auto emit = [&](const std::string& tpl, const std::string& out) {
        std::string body = read_template((td / tpl).string());
        write_file(target / out, render(body, vars));
    };
    emit("app.zynta.tpl",        "app.zynta");
    emit("zynta.toml.tpl",       "zynta.toml");
    emit("README.md.tpl",        "README.md");
    emit("gitignore.tpl",        ".gitignore");
    emit("schema.sql.tpl",       "schema.sql");

    say("done. next steps:");
    std::printf("    cd %s\n", name.c_str());
    std::printf("    zynta dev          # run on http://127.0.0.1:8080\n");
    std::printf("    zynta build        # compile to a native binary\n");
    return 0;
}

int cmd_dev(int /*argc*/, char** /*argv*/) {
    // shell out to `novis zynta-serve app.zynta`. We assume `novis` is on PATH.
    if (!fs::exists("app.zynta")) die("no app.zynta in current directory");

    // The project file (zynta.toml) decides the address the server binds
    // to and the database the app talks to. Both are handed to the novis
    // runtime through the environment: ZYNTA_HOST / ZYNTA_PORT override
    // the address written in the app source, ZYNTA_DB_URL selects the
    // database. An environment variable that is already set wins over the
    // file, so a developer can override the config without editing it.
    std::string address = "the address in app.zynta";
    if (fs::exists("zynta.toml")) {
        // A directory (or any other non-regular file) named zynta.toml
        // cannot be read as a project file. Opening it would silently
        // yield an empty file, and an empty file is a valid project file
        // with no settings - so the server would start on an address the
        // file never asked for. Say so instead.
        if (!fs::is_regular_file("zynta.toml")) {
            die("zynta.toml is not a regular file");
        }
        zynta::Config config;
        zynta::ConfigResult parsed =
            zynta::parse_config(read_file("zynta.toml"), &config);
        if (!parsed.ok) die("zynta.toml: " + parsed.message);

        if (config.server.has_host && !std::getenv("ZYNTA_HOST")) {
            set_env("ZYNTA_HOST", config.server.host);
        }
        if (config.server.has_port && !std::getenv("ZYNTA_PORT")) {
            set_env("ZYNTA_PORT", std::to_string(config.server.port));
        }
        if (config.db.has_url && !std::getenv("ZYNTA_DB_URL")) {
            set_env("ZYNTA_DB_URL", config.db.url);
        }
        if (config.server.has_host || config.server.has_port) {
            // Only say what the file really fixes. When the file sets the
            // host but not the port, the server still binds the port from
            // the app source - printing a made up port would send the
            // user to an address that is not served.
            std::string what;
            if (config.server.has_host) what = "host " + config.server.host;
            if (config.server.has_port) {
                if (!what.empty()) what += ", ";
                what += "port " + std::to_string(config.server.port);
            }
            if (config.server.has_host && config.server.has_port) {
                address = "http://" + config.server.host + ":" +
                          std::to_string(config.server.port);
            } else {
                address = what + " (the rest from app.zynta)";
            }
        }
    }

    say("starting zynta dev server on " + address +
        " (novis zynta-serve app.zynta)");
    // std::system() returns the wait status, not the exit code: the low
    // byte holds the exit code, the next byte the signal. Truncating that
    // to an int would report a failed server as a success (exit 0), which
    // is exactly the failure this command should surface.
    const int status = std::system("novis zynta-serve app.zynta");
    if (status == -1) {
        die("could not run 'novis zynta-serve app.zynta'");
    }
    return exit_status_of(status);
}

// Put the artifact of an earlier build back in place. A build that
// fails must not leave the project without the last binary that worked.
void restore_previous_artifact(const std::string& artifact, const std::string& backup) {
    std::error_code ec;
    if (!fs::exists(backup, ec) || ec) return;
    std::error_code rm_ec;
    fs::remove(artifact, rm_ec);
    std::error_code ren_ec;
    fs::rename(backup, artifact, ren_ec);
    if (ren_ec) {
        std::fprintf(stderr, "\033[1;33mwarning:\033[0m the previous artifact could not be restored; it is kept at %s\n",
                     backup.c_str());
    }
}

int cmd_build(int argc, char** argv) {
    // `zynta build` produces a native binary at ./build/app using the novis
    // native backend. We delegate to `novis build app.zynta`.
    if (!fs::exists("app.zynta")) die("no app.zynta in current directory");
    (void)argc; (void)argv;
    say("compiling app.zynta to a native binary");
    // The directory of the artifact belongs to the command: the user asked
    // for a binary and not for a directory to create first. `novis build`
    // creates the parent directories of the path it is given as well, but
    // the project layout says the artifact lives in ./build, so the
    // directory is created here where the contract lives.
    std::error_code ec;
    fs::create_directories("build", ec);
    if (ec && !fs::exists("build")) {
        die("cannot create the build directory: " + ec.message());
    }
    // An artifact from an earlier build is moved aside before the new
    // one starts, not deleted. Two things have to hold at the same time:
    // the artifact the command reports has to be the one this build
    // produced, and a build that fails must not throw away the last
    // binary that worked. The old artifact is therefore renamed out of
    // the way and put back when the build does not produce a new one.
    const std::string artifact = "build/app";
    const std::string backup = "build/.app.previous";
    {
        std::error_code rm_ec;
        fs::remove(backup, rm_ec);
    }
    if (fs::exists(artifact)) {
        std::error_code ren_ec;
        fs::rename(artifact, backup, ren_ec);
        if (ren_ec) {
            // The rename failed (an odd filesystem, a directory in the
            // way). Fall back to removing the artifact: a stale binary
            // must never be reported as the result of this build.
            std::error_code rm_ec;
            fs::remove(artifact, rm_ec);
            if (rm_ec && fs::exists(artifact)) {
                die("cannot remove the previous build/app: " + rm_ec.message());
            }
        }
    }
    // std::system() returns the wait status, not the exit code. Passing
    // that raw status on would report a failed build as a success.
    const int status = std::system("novis build app.zynta -o build/app");
    if (status == -1) {
        restore_previous_artifact(artifact, backup);
        die("could not run 'novis build app.zynta -o build/app'");
    }
    const int rc = exit_status_of(status);
    if (rc != 0) {
        // The compiler's own diagnostic has already been printed by the
        // child process, so the message here names what is missing rather
        // than repeating it.
        restore_previous_artifact(artifact, backup);
        std::fprintf(stderr, "\033[1;31merror:\033[0m the build failed; build/app was not produced\n");
        return rc;
    }
    // A successful exit is not proof of an artifact: the compiler can be
    // swapped for another one, and the user is left with a project that
    // has no binary. The command reports what it actually produced.
    if (!fs::exists(artifact)) {
        restore_previous_artifact(artifact, backup);
        std::fprintf(stderr, "\033[1;31merror:\033[0m the build reported success but build/app was not produced\n");
        return 1;
    }
    // The artifact has to be a program: a file the user cannot run is not
    // the binary the command promised.
    {
        std::error_code st_ec;
        const fs::file_status st = fs::status(artifact, st_ec);
        const bool executable =
            !st_ec && (st.permissions() & (fs::perms::owner_exec | fs::perms::group_exec |
                                          fs::perms::others_exec)) != fs::perms::none;
        if (!executable) {
            std::error_code rm_ec;
            fs::remove(artifact, rm_ec);
            restore_previous_artifact(artifact, backup);
            std::fprintf(stderr, "\033[1;31merror:\033[0m the build reported success but produced no executable at build/app\n");
            return 1;
        }
    }
    {
        std::error_code rm_ec;
        fs::remove(backup, rm_ec);
    }
    say("built build/app");
    return 0;
}

int cmd_help() {
    std::printf("zynta — the web framework for novis\n");
    std::printf("\n");
    std::printf("usage:\n");
    std::printf("    zynta new <name> [--db=sqlite|postgres|mysql]\n");
    std::printf("        scaffold a new project in ./<name>\n");
    std::printf("    zynta dev\n");
    std::printf("        run the local dev server (calls novis zynta-serve)\n");
    std::printf("    zynta build\n");
    std::printf("        compile app.zynta to a native binary via novis build\n");
    std::printf("    zynta help\n");
    std::printf("        show this message\n");
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 1) return cmd_help();
    g_argv0 = argv[0];
    if (argc < 2) return cmd_help();
    std::string cmd = argv[1];
    if (cmd == "new")   return cmd_new(argc - 2, argv + 2);
    if (cmd == "dev")   return cmd_dev(argc - 2, argv + 2);
    if (cmd == "build") return cmd_build(argc - 2, argv + 2);
    if (cmd == "help" || cmd == "--help" || cmd == "-h") return cmd_help();
    std::fprintf(stderr, "zynta: unknown command '%s' (try 'zynta help')\n", cmd.c_str());
    return 2;
}
