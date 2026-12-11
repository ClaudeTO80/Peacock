/**
 * @file main.cpp
 * @brief Entry point of the Peacock agent prototype.
 *
 * Serves the liveness endpoint `GET /health` over TLS, which the dispatcher
 * polls to decide whether this machine is reachable, and `POST
 * /runs/{attemptId}/start`, which admits a run idempotently and launches its
 * job through the detached `peacock_wrapper` executable. A background monitor
 * keeps run states in line with the wrapper files while the agent runs. TLS is
 * mandatory: the agent refuses to start without a certificate and private key.
 * On SIGINT or SIGTERM the agent enters the `DRAINING` state: it keeps answering
 * `/health` with that state for a short grace window, so the dispatcher can see
 * the announced shutdown, then closes the listener. The event log is added in a
 * later version.
 */
#include <httplib.h>

#include "Peacock/AtomicFile.hpp"
#include "Peacock/AttemptRecovery.hpp"
#include "Peacock/JobSpec.hpp"
#include "Peacock/RunRegistry.hpp"

#include <TK4CPP/Process.hpp>

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <expected>
#include <filesystem>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#ifndef PEACOCK_VERSION
#define PEACOCK_VERSION "0.0.0"
#endif

namespace {

constexpr const char* kDefaultHost = "127.0.0.1";
constexpr int kDefaultPort = 8080;

/// Time during which `/health` keeps answering `DRAINING` before the listener closes.
/// Initial value, to be calibrated against the dispatcher poll interval.
constexpr std::chrono::seconds kDrainGrace{2};

/// How long a start request waits for the wrapper to record the job's identity.
constexpr std::chrono::seconds kLaunchConfirmTimeout{5};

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
    std::string templatesDir = "peacock-templates";  ///< Root of the job templates.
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
        if (arg == "--cert" || arg == "--key" || arg == "--runs-dir" || arg == "--templates-dir" ||
            arg == "--orphan-timeout" || arg == "--poll-ms") {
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
            } else if (arg == "--templates-dir") {
                out.templatesDir = value;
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
 * @brief Escapes a string for use inside a JSON string literal.
 * @param text Text to escape.
 * @return The escaped text, without surrounding quotes.
 */
std::string jsonEscape(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    for (const char c : text) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (static_cast<unsigned char>(c) < 0x20) {
                    char buffer[8];
                    std::snprintf(buffer, sizeof(buffer), "\\u%04x", static_cast<unsigned char>(c));
                    out += buffer;
                } else {
                    out.push_back(c);
                }
        }
    }
    return out;
}

/**
 * @brief Builds a JSON error body.
 * @param message Human-readable reason.
 * @return `{"error":"<message>"}`, escaped.
 */
std::string errorBody(std::string_view message) {
    return R"({"error":")" + jsonEscape(message) + R"("})";
}

/**
 * @brief Starts the detached wrapper for one attempt.
 * @details The wrapper owns the job from here on. Its diagnostics go to `wrapper.log` in the attempt directory.
 * @param wrapper Path of the peacock_wrapper executable.
 * @param attemptDir Directory of the attempt, created by the registry.
 * @param spec Expanded job.
 * @return Nothing if the wrapper was started, otherwise the reason.
 */
std::expected<void, std::string> launchWrapper(const std::filesystem::path& wrapper,
                                               const std::filesystem::path& attemptDir,
                                               const peacock::JobSpec& spec) {
    std::vector<std::string> arguments = {"--attempt-dir", attemptDir.string()};
    if (!spec.workdir.empty()) {
        arguments.push_back("--workdir");
        arguments.push_back(spec.workdir);
    }
    arguments.emplace_back("--");
    arguments.push_back(spec.command);
    arguments.insert(arguments.end(), spec.args.begin(), spec.args.end());

    TK4CPP::Process::DetachOptions detach;
    detach.stderr_file = (attemptDir / "wrapper.log").string();
    auto identity = TK4CPP::Process::Process::start_detached(wrapper.string(), arguments, detach);
    if (!identity) {
        return std::unexpected(identity.error().message);
    }

    // The wrapper records `identity` once the job runs. If it never appears, the job did not start:
    // the request is reported as failed instead of accepted.
    const auto deadline = std::chrono::steady_clock::now() + kLaunchConfirmTimeout;
    std::error_code ec;
    while (!std::filesystem::exists(attemptDir / "identity", ec)) {
        if (std::chrono::steady_clock::now() >= deadline) {
            return std::unexpected("the job did not start; see wrapper.log in the attempt directory");
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    return {};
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
                     "[--templates-dir DIR] [--orphan-timeout SECONDS] [--poll-ms MILLISECONDS] "
                     "(TLS is required; peacock_wrapper must sit next to the agent)\n",
                     argv[0]);
        return 2;
    }

    std::error_code selfError;
    const std::filesystem::path wrapperPath =
        std::filesystem::read_symlink("/proc/self/exe", selfError).parent_path() / "peacock_wrapper";
    if (selfError || !std::filesystem::exists(wrapperPath)) {
        std::fprintf(stderr, "peacock_wrapper not found next to the agent (looked for %s)\n",
                     wrapperPath.c_str());
        return 1;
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
    // Cancels a job that is accepted or running. The marker is picked up by the wrapper, which stops
    // the job and records KILLED_BY_REQUEST. A job still starting is stopped as soon as it runs.
    server.Post(R"(/runs/([^/]+)/cancel)", [&](const httplib::Request& req, httplib::Response& res) {
        const std::string attemptId = req.matches[1];
        if (!peacock::RunRegistry::isValidAttemptId(attemptId)) {
            res.status = 400;
            res.set_content(errorBody("invalid attemptId"), "application/json");
            return;
        }
        const std::filesystem::path attemptDir = std::filesystem::path(options.runsDir) / attemptId;
        std::error_code ec;
        if (!std::filesystem::is_directory(attemptDir, ec)) {
            res.status = 404;
            res.set_content(errorBody("unknown attemptId"), "application/json");
            return;
        }

        const auto runs = registry.list();
        if (!runs) {
            res.status = 500;
            res.set_content(errorBody("registry error"), "application/json");
            return;
        }
        std::string state;
        for (const auto& run : *runs) {
            if (run.attemptId == attemptId) {
                state = run.state;
            }
        }
        if (state != "ACCEPTED" && state != "RUNNING") {
            res.status = 409;
            res.set_content(errorBody("the job cannot be cancelled in state " +
                                      (state.empty() ? std::string("NONE") : state)),
                            "application/json");
            return;
        }
        if (auto written = peacock::writeFileAtomic(attemptDir / "cancel_requested", ""); !written) {
            res.status = 500;
            res.set_content(errorBody("cannot record cancel request: " + written.error()), "application/json");
            return;
        }
        res.status = 202;
        res.set_content(R"({"attemptId":")" + attemptId + R"(","cancel":"requested","state":")" + state +
                            R"("})",
                        "application/json");
    });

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
    server.Post(R"(/runs/([^/]+)/start)", [&](const httplib::Request& req, httplib::Response& res) {
        const std::string attemptId = req.matches[1];

        // The body is validated before admission, so a rejected request leaves no lock behind.
        const auto spec = peacock::parseJobRequest(req.body, options.templatesDir);
        if (!spec) {
            res.status = 400;
            res.set_content(errorBody(spec.error().message), "application/json");
            return;
        }
        if (!spec->workdir.empty() && !std::filesystem::is_directory(spec->workdir)) {
            res.status = 400;
            res.set_content(errorBody("workdir does not exist"), "application/json");
            return;
        }

        const auto result = registry.start(attemptId);
        if (!result) {
            const bool invalid =
                result.error().code == peacock::RunRegistryErrorCode::InvalidAttemptId;
            res.status = invalid ? 400 : 500;
            res.set_content(errorBody(invalid ? "invalid attemptId" : "registry error"),
                            "application/json");
            return;
        }
        if (result->outcome == peacock::StartOutcome::Created) {
            // The lock was created by this request; the job starts only now, once.
            const auto launched =
                launchWrapper(wrapperPath, std::filesystem::path(options.runsDir) / attemptId, *spec);
            if (!launched) {
                // The job never started: the attempt is closed with START_FAIL, so a retry gets this state
                // back instead of creating a second launch. The lock stays, as the record of the attempt.
                (void)registry.setState(attemptId, "START_FAIL");
                res.status = 500;
                res.set_content(errorBody("launch failed: " + launched.error()), "application/json");
                return;
            }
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
