// =============================================================================
// zynta — HTTP server host-resolution regression tests
// =============================================================================
// The server used to hand the host straight to inet_pton(), which only
// understands numeric IPv4 addresses. Anything else ("localhost", a name
// from /etc/hosts, a typo) left the address at 0.0.0.0, so the server
// silently listened on *every* interface while printing a loopback URL.
// These tests pin the fixed behaviour:
//
//   * a host name is resolved and the server binds to that address
//   * a numeric address binds exactly that address
//   * a host that cannot be resolved is an error, not an open server
//   * an empty host still means "every interface" (the documented default)
// =============================================================================

#include <chrono>
#include <cstdio>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>

#include "zynta_http.h"

namespace {

int failures = 0;

void check(bool cond, const std::string& what) {
    if (!cond) {
        std::printf("FAIL: %s\n", what.c_str());
        ++failures;
    }
}

// Start a server on the given host, wait until it is bound and return the
// address it ended up on.
std::string bind_address(const std::string& host, int* port_out) {
    auto server = std::make_shared<zynta::Server>(2);
    std::thread worker([server, host] { server->run(host, 0); });
    for (int i = 0; i < 200 && server->bound_port() == 0; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    const int port = server->bound_port();
    const std::string address = server->bound_address();
    server->stop();
    worker.join();
    if (port_out) *port_out = port;
    return address;
}

}  // namespace

int main() {
    // 1. A host name is resolved: "localhost" binds the loopback address,
    //    not every interface.
    {
        int port = 0;
        const std::string address = bind_address("localhost", &port);
        check(port != 0, "the server bound a port");
        check(address == "127.0.0.1",
              "localhost must bind 127.0.0.1, got '" + address + "'");
    }

    // 2. A numeric address binds exactly that address.
    {
        int port = 0;
        const std::string address = bind_address("127.0.0.1", &port);
        check(port != 0, "the server bound a port");
        check(address == "127.0.0.1",
              "127.0.0.1 must bind 127.0.0.1, got '" + address + "'");
    }

    // 3. A host that cannot be resolved is a loud error. The old code
    //    ignored the failure and bound 0.0.0.0.
    {
        zynta::Server server(2);
        bool threw = false;
        std::string message;
        try {
            server.run("no-such-host.invalid", 0);
        } catch (const std::exception& ex) {
            threw = true;
            message = ex.what();
        }
        check(threw, "an unresolvable host must throw");
        check(message.find("cannot resolve host") != std::string::npos,
              "the error must name the host, got '" + message + "'");
    }

    // 4. An empty host keeps its meaning: every interface.
    {
        int port = 0;
        const std::string address = bind_address("", &port);
        check(port != 0, "the server bound a port");
        check(address == "0.0.0.0",
              "an empty host must bind 0.0.0.0, got '" + address + "'");
    }

    if (failures == 0) {
        std::printf("zynta http host tests: ok\n");
        return 0;
    }
    std::printf("zynta http host tests: %d failure(s)\n", failures);
    return 1;
}
