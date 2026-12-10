/**
 * @file main.cpp
 * @brief Entry point of the Peacock agent prototype.
 *
 * Serves the liveness endpoint `GET /health` over TLS, which the dispatcher
 * polls to decide whether this machine is reachable, and `POST
 * /runs/{attemptId}/start`, which admits a run idempotently (launching the
 * process is not implemented yet). A background monitor keeps run states in
 * line with the wrapper files while the agent runs. TLS is mandatory: the agent refuses to
 * start without a certificate and private key. On SIGINT or
 * SIGTERM the agent enters the `DRAINING` state: it keeps answering `/health`
 * with that state for a short grace window, so the dispatcher can see the
 * announced shutdown, then closes the listener. Run states and the event log
 * are added in later versions.
 */
#include <httplib.h>

#include "Peacock/AttemptRecovery.hpp"
#include "Peacock/RunRegistry.hpp"

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>
#include <utility>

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

/// Set by the main thread after the listener has stopped, to end the state monitor.
std::atomic<bool> g_monitorStop{false};

/**
 * @brief Command-line settings of the agent.
 */
struct Options {
    int port = kDefaultPort;   ///< TCP port on 127.0.0.1.
    std::string certPath;      ///< PEM certificate; required.
    std::string keyPath;       ///< PEM private key; required.
    std::string runsDir = "peacock-runs";  ///< Root of the per-attempt run registry.
    long orphanTimeoutSeconds = 60;        ///< Age after which a stateless start lock is ORPHANED_START.
    long pollMilliseconds = 1000;          ///< Interval of the background state monitor.
};

/**
 * @brief Records that a termination signal was received.
 * @param signal Signal number (unused; both SIGINT and SIGTERM mean shutdown).
 */
void onShutdownSignal(int /*signal*/) {
    g_shutdownRequested = 1;
}

/**
 * @brief Parses a port number.
 * @param arg Text to parse.
 * @return A port in 1..65535, or -1 if the text is not a valid port.
 */
int parsePort(const char* arg) {
    char* end = nullptr;
    const long value = std::strtol(arg, &end, 10);
    if (end == arg || *end != '\0' || value < 1 || value > 65535) {
        return -1;
    }
    return static_cast<int>(value);
}

/**
 * @brief Parses `[port] --cert FILE --key FILE`.
 * @param argc Argument count.
 * @param argv Argument vector.
 * @param out Receives the parsed options on success.
 * @return true if the arguments are valid and both TLS files are given.
 */
bool parseArgs(int argc, char** argv, Options& out) {
    bool portSeen = false;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--cert" || arg == "--key" || arg == "--runs-dir" || arg == "--orphan-timeout" ||
            arg == "--poll-ms") {
            if (i + 1 >= argc) {
                return false;
            }
            const std::string value = argv[++i];
            if (arg == "--cert") {
                out.certPath = value;
            } else if (arg == "--key") {
                out.keyPath = value;
            } else if (arg == "--runs-dir") {
                out.runsDir = value;
            } else {
                char* end = nullptr;
                const long number = std::strtol(value.c_str(), &end, 10);
                if (end == value.c_str() || *end != '\0' || number < 0) {
                    return false;
                }
                if (arg == "--orphan-timeout") {
                    out.orphanTimeoutSeconds = number;
                } else {
                    if (number == 0) {
                        return false;  // a zero interval would spin the monitor
                    }
                    out.pollMilliseconds = number;
                }
            }
        } else if (!portSeen) {
            out.port = parsePort(argv[i]);
            if (out.port < 0) {
                return false;
            }
            portSeen = true;
        } else {
            return false;
        }
    }
    return !out.certPath.empty() && !out.keyPath.empty();
}

/**
 * @brief Maps a start outcome to a JSON description and an HTTP status.
 * @param outcome Result returned by RunRegistry::start().
 * @return Name used in the response and the HTTP status code.
 */
std::pair<const char*, int> describeOutcome(peacock::StartOutcome outcome) {
    switch (outcome) {
        case peacock::StartOutcome::Created:
            return {"created", 202};
        case peacock::StartOutcome::Existing:
            return {"existing", 200};
        case peacock::StartOutcome::InProgress:
            return {"in_progress", 409};
        case peacock::StartOutcome::OrphanedStart:
            return {"orphaned_start", 409};
    }
    return {"unknown", 500};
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
 * @brief Starts the agent HTTPS server and runs it until a termination signal.
 *
 * Usage: `peacock_agent [port] --cert CERT.pem --key KEY.pem`. The server
 * listens on 127.0.0.1 only and always uses TLS.
 *
 * @param argc Argument count.
 * @param argv Argument vector.
 * @return 0 on normal shutdown, 2 on invalid arguments or unusable TLS files,
 *         1 if the port cannot be bound.
 */
int main(int argc, char** argv) {
    Options options;
    if (!parseArgs(argc, argv, options)) {
        std::fprintf(stderr,
                     "usage: %s [port] --cert CERT.pem --key KEY.pem [--runs-dir DIR] "
                     "[--orphan-timeout SECONDS] [--poll-ms MILLISECONDS] (TLS is required)\n",
                     argv[0]);
        return 2;
    }

    httplib::SSLServer server(options.certPath.c_str(), options.keyPath.c_str());
    if (!server.is_valid()) {
        std::fprintf(stderr, "cannot load certificate %s or key %s\n",
                     options.certPath.c_str(), options.keyPath.c_str());
        return 2;
    }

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

    // Idempotent per attemptId: a repeated request never starts a second run.
    peacock::RunRegistry registry(
        options.runsDir, std::chrono::seconds(options.orphanTimeoutSeconds));

    // The agent does not trust its memory after a restart: states are rebuilt from the
    // wrapper files before any request is served.
    const auto reconciled = peacock::reconcileRuns(registry, peacock::linuxProcessStartTime);
    if (!reconciled) {
        std::fprintf(stderr, "cannot reconcile runs in %s: %s\n",
                     options.runsDir.c_str(), reconciled.error().message.c_str());
        return 1;
    }
    std::printf("reconciled %zu attempt(s), %zu updated\n", reconciled->examined,
                reconciled->updated);
    server.Get("/runs", [&registry](const httplib::Request&, httplib::Response& res) {
        const auto runs = registry.list();
        if (!runs) {
            res.status = 500;
            res.set_content(R"({"error":"registry error"})", "application/json");
            return;
        }
        std::string body = "[";
        for (std::size_t i = 0; i < runs->size(); ++i) {
            const auto& run = (*runs)[i];
            if (i > 0) {
                body += ",";
            }
            body += R"({"attemptId":")" + run.attemptId + R"(","state":")" + run.state + R"("})";
        }
        body += "]";
        res.set_content(body, "application/json");
    });
    server.Post(R"(/runs/([^/]+)/start)", [&registry](const httplib::Request& req,
                                                       httplib::Response& res) {
        const std::string attemptId = req.matches[1];
        const auto result = registry.start(attemptId);
        if (!result) {
            const bool invalid =
                result.error().code == peacock::RunRegistryErrorCode::InvalidAttemptId;
            res.status = invalid ? 400 : 500;
            res.set_content(R"({"error":")" +
                                std::string(invalid ? "invalid attemptId" : "registry error") +
                                R"("})",
                            "application/json");
            return;
        }
        const auto [name, status] = describeOutcome(result->outcome);
        res.status = status;
        res.set_content(R"({"attemptId":")" + attemptId + R"(","outcome":")" + name +
                            R"(","state":")" + result->state + R"("})",
                        "application/json");
    });

    // Bind in the main thread so a busy port is reported as a startup error.
    if (!server.bind_to_port(kDefaultHost, options.port)) {
        std::fprintf(stderr, "cannot bind %s:%d\n", kDefaultHost, options.port);
        return 1;
    }

    std::signal(SIGINT, onShutdownSignal);
    std::signal(SIGTERM, onShutdownSignal);

    std::printf("peacock_agent %s listening on https://%s:%d\n", PEACOCK_VERSION,
                kDefaultHost, options.port);
    std::fflush(stdout);

    std::thread serving([&server] { server.listen_after_bind(); });

    // Real-time state: recompute non-final attempts from their wrapper files. This
    // thread is the only writer of states after startup; the HTTP handlers only read
    // them and create new attempts.
    std::thread monitor([&registry, &options] {
        while (!g_monitorStop.load()) {
            const auto report = peacock::reconcileRuns(registry, peacock::linuxProcessStartTime);
            if (!report) {
                std::fprintf(stderr, "state monitor: %s\n", report.error().message.c_str());
            } else if (report->updated > 0) {
                std::printf("state monitor: %zu attempt(s) updated\n", report->updated);
                std::fflush(stdout);
            }
            for (long waited = 0; waited < options.pollMilliseconds && !g_monitorStop.load();
                 waited += 50) {
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
            }
        }
    });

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
    g_monitorStop = true;
    monitor.join();
    return 0;
}
