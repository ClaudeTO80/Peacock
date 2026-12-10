/**
 * @file main.cpp
 * @brief Entry point of the Peacock agent prototype.
 *
 * Serves the liveness endpoint `GET /health`, which the dispatcher polls to
 * decide whether this machine is reachable. On SIGINT or SIGTERM the agent
 * enters the `DRAINING` state: it keeps answering `/health` with that state
 * for a short grace window, so the dispatcher can see the announced shutdown,
 * then closes the listener. Run states and the event log are added in later
 * versions.
 */
#include <httplib.h>

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>

#ifndef PEACOCK_VERSION
#define PEACOCK_VERSION "0.0.0"
#endif

namespace {

constexpr const char* kDefaultHost = "127.0.0.1";
constexpr int kDefaultPort = 8080;

/// Time during which `/health` keeps answering `DRAINING` before the listener closes.
/// Initial value, to be calibrated against the dispatcher poll interval.
constexpr std::chrono::seconds kDrainGrace{2};

/// Set from the signal handler; only sig_atomic_t is written there.
volatile std::sig_atomic_t g_shutdownRequested = 0;

/// Set by the main thread once shutdown has been requested.
std::atomic<bool> g_draining{false};

/**
 * @brief Records that a termination signal was received.
 * @param signal Signal number (unused; both SIGINT and SIGTERM mean shutdown).
 */
void onShutdownSignal(int /*signal*/) {
    g_shutdownRequested = 1;
}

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

/**
 * @brief Returns the agent state reported by `/health`.
 * @return `DRAINING` after a shutdown request, `UP` otherwise.
 */
const char* currentState() {
    return g_draining.load() ? "DRAINING" : "UP";
}

}  // namespace

/**
 * @brief Starts the agent HTTP server and runs it until a termination signal.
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
    // cpp-httplib defaults to SO_REUSEPORT on Linux, which lets a second agent
    // bind a port already in use. SO_REUSEADDR keeps restarts working over
    // TIME_WAIT without allowing a second listener.
    server.set_socket_options([](auto sock) {
        httplib::set_socket_opt(sock, SOL_SOCKET, SO_REUSEADDR, 1);
    });
    server.Get("/health", [](const httplib::Request&, httplib::Response& res) {
        const std::string body = std::string(R"({"state":")") + currentState() +
                                 R"(","version":")" + PEACOCK_VERSION + R"("})";
        res.set_content(body, "application/json");
    });

    // Bind in the main thread so a busy port is reported as a startup error.
    if (!server.bind_to_port(kDefaultHost, port)) {
        std::fprintf(stderr, "cannot bind %s:%d\n", kDefaultHost, port);
        return 1;
    }

    std::signal(SIGINT, onShutdownSignal);
    std::signal(SIGTERM, onShutdownSignal);

    std::printf("peacock_agent %s listening on %s:%d\n", PEACOCK_VERSION, kDefaultHost, port);
    std::fflush(stdout);

    std::thread serving([&server] { server.listen_after_bind(); });

    while (g_shutdownRequested == 0) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }

    g_draining = true;
    std::printf("shutdown requested, draining for %lld s\n",
                static_cast<long long>(kDrainGrace.count()));
    std::fflush(stdout);

    std::this_thread::sleep_for(kDrainGrace);
    server.stop();
    serving.join();
    return 0;
}
