/**
 * @file main.cpp
 * @brief Entry point of the Peacock agent prototype.
 *
 * Serves the liveness endpoint `GET /health`, which the dispatcher polls to
 * decide whether this machine is reachable. Run states and the event log are
 * added in later versions.
 */
#include <httplib.h>

#include <cstdlib>
#include <cstdio>
#include <string>

#ifndef PEACOCK_VERSION
#define PEACOCK_VERSION "0.0.0"
#endif

namespace {

constexpr const char* kDefaultHost = "127.0.0.1";
constexpr int kDefaultPort = 8080;

/**
 * @brief Parses the optional port argument.
 * @param arg Text passed on the command line, may be null.
 * @return A port in 1..65535, or -1 if the text is not a valid port.
 */
int parsePort(const char* arg) {
    if (arg == nullptr) {
        return kDefaultPort;
    }
    char* end = nullptr;
    const long value = std::strtol(arg, &end, 10);
    if (end == arg || *end != '\0' || value < 1 || value > 65535) {
        return -1;
    }
    return static_cast<int>(value);
}

}  // namespace

/**
 * @brief Starts the agent HTTP server.
 *
 * Usage: `peacock_agent [port]`. The server listens on 127.0.0.1 only.
 *
 * @param argc Argument count.
 * @param argv Argument vector; argv[1] is an optional port.
 * @return 0 on normal shutdown, 2 on invalid arguments, 1 if the port cannot be bound.
 */
int main(int argc, char** argv) {
    const int port = parsePort(argc > 1 ? argv[1] : nullptr);
    if (port < 0) {
        std::fprintf(stderr, "usage: %s [port]\n", argv[0]);
        return 2;
    }

    httplib::Server server;
    server.Get("/health", [](const httplib::Request&, httplib::Response& res) {
        const std::string body =
            std::string(R"({"state":"UP","version":")") + PEACOCK_VERSION + R"("})";
        res.set_content(body, "application/json");
    });

    std::printf("peacock_agent %s listening on %s:%d\n", PEACOCK_VERSION, kDefaultHost, port);
    std::fflush(stdout);
    if (!server.listen(kDefaultHost, port)) {
        std::fprintf(stderr, "cannot bind %s:%d\n", kDefaultHost, port);
        return 1;
    }
    return 0;
}
