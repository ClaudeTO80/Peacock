/**
 * @file main.cpp
 * @brief Entry point of the Peacock agent prototype (version 0.1.0).
 *
 * @details
 * The agent serves a single liveness endpoint, `GET /health`, over TLS only. The dispatcher
 * polls it to decide whether this machine is reachable (design, section 3: the dispatcher is
 * the authority on reachability). Run states, the event log and authentication are added in
 * later versions.
 *
 * Dependencies:
 * - cpp-httplib v0.70.0 for HTTPS, `3rdParty/cpp-httplib`, https://github.com/yhirose/cpp-httplib
 * - OpenSSL 3.0 or later, used by cpp-httplib for TLS, https://www.openssl.org/docs/
 * - TK4CPP::JSON from the TK4CPP framework, `3rdParty/tk4cpp`, https://github.com/ClaudeTO80/tk4cpp
 *
 * @see docs/design-decisions.md (sections 1 and 2: architecture and authentication)
 */
#include <httplib.h>

#include <cstdio>
#include <cstdlib>
#include <expected>
#include <string>
#include <utility>

#include <TK4CPP/JSON/Json.h>
#include <TK4CPP/JSON/Value.h>

#ifndef PEACOCK_VERSION
/// Fallback version string, used only when the build does not define PEACOCK_VERSION.
#define PEACOCK_VERSION "0.0.0"
#endif

namespace {

/// Address the agent binds to. Only the loopback interface is exposed in this version.
constexpr const char* kListenHost = "127.0.0.1";

/// Port used when `--port` is not given.
constexpr int kDefaultPort = 8443;

/**
 * @brief Command-line options of the agent.
 *
 * @see parseArgs
 */
struct AgentOptions {
    std::string certPath;     ///< PEM certificate chain for TLS. Required.
    std::string keyPath;      ///< PEM private key matching the certificate. Required.
    int port = kDefaultPort;  ///< TCP port to listen on, 1 to 65535.
};

/**
 * @brief Parses the command line `--cert <file> --key <file> [--port <n>]`.
 *
 * @details
 * Each option takes exactly one value. Unknown options, a missing value, a port outside
 * 1 to 65535, or a missing `--cert` or `--key` are errors. TLS is mandatory, so the agent
 * never starts without a certificate and key.
 *
 * @param argc Argument count, as passed to main().
 * @param argv Argument vector, as passed to main().
 * @return The parsed options, or a human-readable error message.
 *
 * @note The parser is intentionally minimal. No option library is used, to keep the
 *       dependency list short during the prototype phase.
 */
std::expected<AgentOptions, std::string> parseArgs(int argc, char** argv) {
    AgentOptions opts;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        const bool hasValue = i + 1 < argc;
        if (arg == "--cert" && hasValue) {
            opts.certPath = argv[++i];
        } else if (arg == "--key" && hasValue) {
            opts.keyPath = argv[++i];
        } else if (arg == "--port" && hasValue) {
            char* end = nullptr;
            const long value = std::strtol(argv[++i], &end, 10);
            if (end == argv[i] || *end != '\0' || value < 1 || value > 65535) {
                return std::unexpected("invalid port");
            }
            opts.port = static_cast<int>(value);
        } else {
            return std::unexpected("unknown or incomplete argument: " + arg);
        }
    }
    if (opts.certPath.empty() || opts.keyPath.empty()) {
        return std::unexpected("--cert and --key are required (TLS is mandatory)");
    }
    return opts;
}

/**
 * @brief Handles `GET /health`.
 *
 * @details
 * Returns `200 OK` with an `application/json` body `{"state":"UP","version":"<version>"}`.
 * The body is built with TK4CPP::JSON, so keys are emitted in the order the JSON module sorts
 * them. The endpoint does not check any state yet; `DRAINING` is added with the shutdown logic
 * (see TODO.md).
 *
 * @param req Incoming request. Not inspected in this version.
 * @param res Response to fill.
 *
 * @see https://github.com/ClaudeTO80/tk4cpp (module JSON)
 */
void handleHealth(const httplib::Request& req, httplib::Response& res) {
    (void)req;
    TK4CPP::JSON::Value::Object body;
    body["state"] = "UP";
    body["version"] = PEACOCK_VERSION;
    res.set_content(TK4CPP::JSON::serialize(TK4CPP::JSON::Value{std::move(body)}),
                    "application/json");
}

}  // namespace

/**
 * @brief Starts the agent HTTPS server and blocks until it stops.
 *
 * @details
 * Startup sequence:
 * 1. Parse the options (see parseArgs()).
 * 2. Load the certificate and key into an httplib::SSLServer. A failure here is reported
 *    before any socket is opened.
 * 3. Install socket options that disable port sharing (see the comment in the function).
 * 4. Register `GET /health` (see handleHealth()).
 * 5. Bind to 127.0.0.1 and serve until the process is terminated.
 *
 * Usage:
 * @code
 * peacock_agent --cert cert.pem --key key.pem [--port 8443]
 * curl --cacert cert.pem https://127.0.0.1:8443/health
 * @endcode
 *
 * @param argc Argument count.
 * @param argv Argument vector.
 * @return 0 on normal shutdown;
 *         1 if the port cannot be bound (for example, another agent already listens on it);
 *         2 on invalid arguments;
 *         3 if the certificate or key cannot be loaded.
 */
int main(int argc, char** argv) {
    auto parsed = parseArgs(argc, argv);
    if (!parsed) {
        std::fprintf(stderr, "%s: %s\n", argv[0], parsed.error().c_str());
        std::fprintf(stderr, "usage: %s --cert <cert.pem> --key <key.pem> [--port <n>]\n", argv[0]);
        return 2;
    }
    const AgentOptions& opts = *parsed;

    httplib::SSLServer server(opts.certPath.c_str(), opts.keyPath.c_str());
    if (!server.is_valid()) {
        std::fprintf(stderr, "cannot load certificate or key (%s, %s)\n",
                     opts.certPath.c_str(), opts.keyPath.c_str());
        return 3;
    }

    // httplib enables SO_REUSEPORT by default (see default_socket_options() in httplib.h).
    // On Linux that lets two processes bind the same port and split connections between them
    // silently, which would give the dispatcher two agents behind one address. This callback
    // replaces the default and keeps only SO_REUSEADDR, which allows a fast restart after the
    // previous socket closes but still rejects a second live listener.
    //
    // The lambda is generic because httplib::SocketOptions takes a platform-specific socket_t.
    server.set_socket_options([](auto sock) {
#ifdef _WIN32
        // Windows: SO_REUSEADDR lets another process steal a bound port, so SO_EXCLUSIVEADDRUSE
        // is used instead to forbid a second bind. UNVERIFIED: not compiled on Windows (see TODO.md).
        httplib::set_socket_opt(sock, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, 1);
#else
        httplib::set_socket_opt(sock, SOL_SOCKET, SO_REUSEADDR, 1);
#endif
    });

    server.Get("/health", handleHealth);

    std::printf("peacock_agent %s (TLS, JSON backend %s) listening on %s:%d\n", PEACOCK_VERSION,
                std::string(TK4CPP::JSON::backend()).c_str(), kListenHost, opts.port);
    std::fflush(stdout);
    if (!server.listen(kListenHost, opts.port)) {
        std::fprintf(stderr, "cannot bind %s:%d\n", kListenHost, opts.port);
        return 1;
    }
    return 0;
}
