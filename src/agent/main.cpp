/**
 * @file main.cpp
 * @brief Entry point of the Peacock agent prototype.
 *
 * Serves the liveness endpoint `GET /health` over TLS, which the dispatcher
 * polls to decide whether this machine is reachable, and `POST
 * /runs/{attemptId}/start`, which admits a run idempotently and launches its
 * job through the detached `peacock_wrapper` executable. A background monitor
 * keeps run states in line with the wrapper files while the agent runs. TLS is
 * mandatory: the agent refuses to start without a certificate, a private key and the CA that signs client
 * certificates. A client without such a certificate is refused during the handshake (mutual TLS).
 * On SIGINT or SIGTERM the agent enters the `DRAINING` state: it keeps answering
 * `/health` with that state for a short grace window, so the dispatcher can see
 * the announced shutdown, then closes the listener.
 *
 * With `--central HOST:PORT` every run-state change is first appended to a durable event log and then
 * applied; a separate thread delivers the logged events to the dispatcher in sequence order and
 * acknowledges them, so an event is kept until the dispatcher has stored it.
 */
#include <httplib.h>

#include "Peacock/AgentClient.hpp"
#include "Peacock/AtomicFile.hpp"
#include "Peacock/EventJournal.hpp"
#include "Peacock/EventLog.hpp"
#include "Peacock/AttemptRecovery.hpp"
#include "Peacock/JobSpec.hpp"
#include "Peacock/AttemptSpec.hpp"
#include "Peacock/RunRegistry.hpp"
#include "Peacock/Scheduler.hpp"
#include "Peacock/SystemMemory.hpp"
#include "EventSender.hpp"
#include "Peacock/Identity.hpp"

#include <TK4CPP/Process.hpp>

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <algorithm>
#include <expected>
#include <fstream>
#include <filesystem>
#include <format>
#include <iterator>
#include <string>
#include <string_view>
#include <map>
#include <mutex>
#include <optional>
#include <sstream>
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

/// Serialises admission, cancel and dispatch, so the queue is read and changed by one caller at a time.
std::mutex g_queueMutex;

/**
 * @brief Default concurrency limit: one job per hardware thread, at least one.
 */
std::size_t defaultMaxJobs() {
    return std::max(1U, std::thread::hardware_concurrency());
}

/**
 * @brief Command-line settings of the agent.
 */
struct Options {
    int port = kDefaultPort;   ///< TCP port on 127.0.0.1.
    std::string certPath;      ///< PEM certificate; required.
    std::string keyPath;       ///< PEM private key; required.
    std::string clientCaPath;  ///< PEM CA that signs the client certificates; required (mutual TLS).
    std::string runsDir = "peacock-runs";  ///< Root of the per-attempt run registry.
    long orphanTimeoutSeconds = 60;        ///< Age after which a stateless start lock is ORPHANED_START.
    long pollMilliseconds = 1000;          ///< Interval of the background state monitor.
    std::size_t maxJobs = defaultMaxJobs();  ///< Concurrency limit: jobs launched and not yet finished.
    std::int64_t agingMinutes = 10;        ///< Waiting minutes that add one point to a queued job's score.
    std::int64_t reserveAfterMinutes = 30; ///< Wait after which a blocked job holds the queue.
    std::string centralAddress;            ///< HOST:PORT of the dispatcher; empty: events are not delivered.
    std::string centralCaPath;             ///< PEM CA that signed the dispatcher's server certificate.
    std::string centralCertPath;           ///< PEM client certificate this agent presents to the dispatcher.
    std::string centralKeyPath;            ///< PEM private key of centralCertPath.
    std::string agentId;                   ///< Identifier of this agent in the dispatcher.
    std::string identityDir = "peacock-identity";  ///< Holds the agent's private key (agent.key).
    std::string eventsFile = "peacock-events.log";  ///< Durable log of run-state events.
    std::vector<std::string> tags;         ///< Labels the dispatcher matches against a job's required tags.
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
        if (arg == "--cert" || arg == "--key" || arg == "--client-ca" || arg == "--runs-dir" ||
            arg == "--orphan-timeout" || arg == "--poll-ms" || arg == "--max-jobs" ||
            arg == "--aging-minutes" || arg == "--reserve-after-minutes" || arg == "--central" ||
            arg == "--central-ca" || arg == "--central-cert" || arg == "--central-key" || arg == "--identity-dir" ||
            arg == "--agent-id" || arg == "--events-file" || arg == "--tags") {
            if (i + 1 >= argc) {
                return false;
            }
            const std::string value = argv[++i];
            if (arg == "--cert") {
                out.certPath = value;
            } else if (arg == "--key") {
                out.keyPath = value;
            } else if (arg == "--client-ca") {
                out.clientCaPath = value;
            } else if (arg == "--central") {
                out.centralAddress = value;
            } else if (arg == "--central-ca") {
                out.centralCaPath = value;
            } else if (arg == "--central-cert") {
                out.centralCertPath = value;
            } else if (arg == "--central-key") {
                out.centralKeyPath = value;
            } else if (arg == "--identity-dir") {
                out.identityDir = value;
            } else if (arg == "--agent-id") {
                out.agentId = value;
            } else if (arg == "--tags") {
                std::string tag;
                for (const char c : value + ",") {
                    if (c == ',') {
                        if (!tag.empty()) out.tags.push_back(tag);
                        tag.clear();
                    } else {
                        tag += c;
                    }
                }
            } else if (arg == "--events-file") {
                out.eventsFile = value;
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
                } else if (arg == "--reserve-after-minutes") {
                    out.reserveAfterMinutes = number;  // zero: a blocked job holds the queue at once
                } else {
                    if (number == 0) {
                        return false;  // a zero limit or interval would stall or spin the agent
                    }
                    if (arg == "--poll-ms") {
                        out.pollMilliseconds = number;
                    } else if (arg == "--max-jobs") {
                        out.maxJobs = static_cast<std::size_t>(number);
                    } else {
                        out.agingMinutes = number;
                    }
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
    if (!out.centralAddress.empty()) {
        // Delivering events needs the dispatcher's address, the CA that signed it, this agent's
        // certificate and an identifier the dispatcher can tell apart from the other agents.
        if (out.centralCaPath.empty() || out.centralCertPath.empty() || out.centralKeyPath.empty() ||
            !peacock::isValidAgentId(out.agentId) || out.centralAddress.find(':') == std::string::npos) {
            return false;
        }
    }
    return !out.certPath.empty() && !out.keyPath.empty() && !out.clientCaPath.empty();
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
            // The wrapper is still alive and may yet start the job after the timeout. The attempt is
            // reported as START_FAIL, so the job must not run: the cancel marker makes the wrapper stop
            // it as soon as it runs, and the attempt ends as TERMINATED, never as a running job.
            if (auto marked = peacock::writeFileAtomic(attemptDir / "cancel_requested", ""); !marked) {
                std::fprintf(stderr, "cannot stop late job in %s: %s\n", attemptDir.c_str(),
                             marked.error().c_str());
            }
            return std::unexpected("the job did not start; see wrapper.log in the attempt directory");
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    return {};
}

/**
 * @brief Milliseconds since the Unix epoch: admission time of a job and the clock of the aging rule.
 */
std::int64_t epochMilliseconds() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

/**
 * @brief Reads and parses the `attempt.json` of an attempt.
 * @param attemptDir Directory of the attempt.
 * @return The spec, or a message when the file is missing or malformed.
 */
std::expected<peacock::AttemptSpec, std::string> loadAttemptSpec(const std::filesystem::path& attemptDir) {
    std::ifstream in(attemptDir / peacock::kAttemptSpecFile, std::ios::binary);
    if (!in) {
        return std::unexpected("attempt.json is missing");
    }
    std::ostringstream text;
    text << in.rdbuf();
    return peacock::parseAttemptSpec(text.str());
}

/**
 * @brief Whether a state holds a concurrency slot and its memory estimate: launched and not finished.
 */
bool occupiesSlot(const std::string& state) {
    return state == "ACCEPTED" || state == "RUNNING" || state == "NOT_CONFIRMED";
}

/**
 * @brief Writes a state for an attempt, retrying once, and reports a failure on stderr.
 * @details A state that cannot be written leaves the attempt in the wrong state: a failed start
 *          that stays ACCEPTED keeps occupying a slot. The failure must therefore never be silent.
 * @return true if the state was written.
 */
bool recordState(peacock::RunRegistry& registry, const std::string& attemptId, std::string_view state) {
    for (int attempt = 1; attempt <= 2; ++attempt) {
        const auto written = registry.setState(attemptId, state);
        if (written) {
            return true;
        }
        std::fprintf(stderr, "scheduler: cannot record %.*s for %s (attempt %d): %s\n",
                     static_cast<int>(state.size()), state.data(), attemptId.c_str(), attempt,
                     written.error().message.c_str());
    }
    return false;
}

/**
 * @brief A job the scheduler chose to launch: its state is ACCEPTED and its wrapper is not started yet.
 */
struct PendingLaunch {
    std::string attemptId;               ///< Attempt to launch.
    std::filesystem::path attemptDir;    ///< Directory of the attempt.
    peacock::JobSpec job;                ///< Expanded job to run.
};

/**
 * @brief Whether an attempt with this identifier is already known to the registry, in any state.
 */
bool attemptExists(peacock::RunRegistry& registry, const std::string& attemptId) {
    const auto runs = registry.list();
    if (!runs) {
        return false;
    }
    for (const auto& run : *runs) {
        if (run.attemptId == attemptId) {
            return true;
        }
    }
    return false;
}

/**
 * @brief Whether a new job needing @p ramMb can start now: a free slot, and memory left after the margin and the
 *        attempts already occupying a slot.
 * @details Caller holds g_queueMutex. Attempts in QUEUED are counted too: they are admitted and launched by the
 *          monitor within one poll, so they hold their place. The estimate is the same one the scheduler uses.
 * @return true if it fits, false if not, or an error if memory or the registry cannot be read.
 */
std::expected<bool, std::string> admissionFits(peacock::RunRegistry& registry, const Options& options,
                                               std::int64_t ramMb) {
    const auto runs = registry.list();
    if (!runs) {
        return std::unexpected(runs.error().message);
    }
    const auto memory = peacock::readMemoryInfo();
    if (!memory) {
        return std::unexpected(memory.error());
    }
    std::size_t occupiedJobs = 0;
    std::int64_t occupiedMb = 0;
    for (const auto& run : *runs) {
        const bool occupies = run.state == "QUEUED" || occupiesSlot(run.state);
        if (!occupies) {
            continue;
        }
        ++occupiedJobs;
        const auto spec = loadAttemptSpec(std::filesystem::path(options.runsDir) / run.attemptId);
        if (spec) {
            occupiedMb += spec->job.ramMb;
        }
    }
    const std::int64_t freeMb = memory->availableMb - peacock::memoryMarginMb(memory->totalMb) - occupiedMb;
    return occupiedJobs < options.maxJobs && freeMb >= ramMb;
}

/**
 * @brief One-minute load average from /proc/loadavg.
 */
std::expected<double, std::string> oneMinuteLoad() {
    std::ifstream in("/proc/loadavg");
    double load = 0.0;
    if (!(in >> load)) {
        return std::unexpected(std::string("cannot read /proc/loadavg"));
    }
    return load;
}

/**
 * @brief The capacity this agent reports to the dispatcher, as JSON.
 * @details ramFreeMb is the figure admissionFits compares against: memory left after the margin and after the jobs
 *          that occupy a slot. A placement the dispatcher computes from it is accepted here unless another job was
 *          admitted in between, and then the start gets 503 NO_CAPACITY.
 * @return The JSON document, or an error if memory, the registry or the load cannot be read.
 */
std::expected<std::string, std::string> capacityJson(peacock::RunRegistry& registry, const Options& options) {
    const auto runs = registry.list();
    if (!runs) {
        return std::unexpected(runs.error().message);
    }
    const auto memory = peacock::readMemoryInfo();
    if (!memory) {
        return std::unexpected(memory.error());
    }
    const auto load = oneMinuteLoad();
    if (!load) {
        return std::unexpected(load.error());
    }
    std::size_t occupiedJobs = 0;
    std::int64_t occupiedMb = 0;
    for (const auto& run : *runs) {
        if (!(run.state == "QUEUED" || occupiesSlot(run.state))) {
            continue;
        }
        ++occupiedJobs;
        const auto spec = loadAttemptSpec(std::filesystem::path(options.runsDir) / run.attemptId);
        if (spec) {
            occupiedMb += spec->job.ramMb;
        }
    }
    const std::int64_t freeMb = memory->availableMb - peacock::memoryMarginMb(memory->totalMb) - occupiedMb;
    const std::size_t slotsFree = occupiedJobs < options.maxJobs ? options.maxJobs - occupiedJobs : 0;

    std::string tags = "[";
    for (std::size_t i = 0; i < options.tags.size(); ++i) {
        if (i > 0) tags += ",";
        tags += peacock::jsonQuote(options.tags[i]);
    }
    tags += "]";
    return std::format(
        R"({{"agentId":{},"os":"linux","cores":{},"cpuLoad":{:.2f},"ramTotalMb":{},"ramFreeMb":{},"slotsFree":{},"tags":{}}})",
        peacock::jsonQuote(options.agentId), std::thread::hardware_concurrency(), *load, memory->totalMb,
        std::max<std::int64_t>(freeMb, 0), slotsFree, tags);
}

/**
 * @brief Chooses the queued jobs to launch now and marks them ACCEPTED.
 * @details Caller holds g_queueMutex. Only the choice and the state change happen here. The launches
 *          run afterwards, without the lock, so that admission and cancel are never kept waiting for a
 *          launch.
 * @return The jobs to launch, in dispatch order.
 */
std::vector<PendingLaunch> planDispatch(peacock::RunRegistry& registry, const Options& options) {
    std::vector<PendingLaunch> pending;
    const auto runs = registry.list();
    const auto memory = peacock::readMemoryInfo();
    if (!runs || !memory) {
        std::fprintf(stderr, "scheduler: cannot read runs or memory; nothing dispatched\n");
        return pending;
    }

    peacock::Capacity capacity;
    capacity.maxJobs = options.maxJobs;
    std::int64_t occupiedMb = 0;
    std::vector<peacock::Candidate> queued;
    std::map<std::string, peacock::AttemptSpec> specs;
    for (const auto& run : *runs) {
        const std::filesystem::path attemptDir = std::filesystem::path(options.runsDir) / run.attemptId;
        const auto spec = loadAttemptSpec(attemptDir);
        if (run.state == "QUEUED") {
            if (!spec) {
                std::fprintf(stderr, "scheduler: %s: %s\n", run.attemptId.c_str(), spec.error().c_str());
                (void)recordState(registry, run.attemptId, "START_FAIL");
                continue;
            }
            queued.push_back({run.attemptId, spec->job.ramMb, spec->job.priority, spec->submittedAtMs});
            specs.emplace(run.attemptId, *spec);
        } else if (run.state == "ACCEPTED" && !spec) {
            // Admission was interrupted between taking the lock and queuing it: it can never run.
            (void)recordState(registry, run.attemptId, "START_FAIL");
        } else if (occupiesSlot(run.state)) {
            ++capacity.occupiedJobs;
            if (spec) {
                occupiedMb += spec->job.ramMb;
            }
        }
    }

    capacity.freeMb = memory->availableMb - peacock::memoryMarginMb(memory->totalMb) - occupiedMb;
    peacock::SchedulePolicy policy;
    policy.agingMinutesPerPoint = options.agingMinutes;
    policy.reserveAfterMinutes = options.reserveAfterMinutes;

    for (const std::string& attemptId : peacock::selectDispatch(queued, capacity, epochMilliseconds(), policy)) {
        if (auto marked = registry.setState(attemptId, "ACCEPTED"); !marked) {
            std::fprintf(stderr, "scheduler: cannot mark %s accepted: %s\n", attemptId.c_str(),
                         marked.error().message.c_str());
            continue;
        }
        pending.push_back({attemptId, std::filesystem::path(options.runsDir) / attemptId,
                           specs.at(attemptId).job});
    }
    return pending;
}

/**
 * @brief Starts the wrapper of each pending job. A job whose start fails is recorded as START_FAIL.
 * @details Caller does NOT hold g_queueMutex. Each launch waits up to the launch timeout for the job's
 *          identity, and that wait must not block /start or /cancel. Only the state write takes the lock.
 */
void runLaunches(peacock::RunRegistry& registry, const std::filesystem::path& wrapperPath,
                 const std::vector<PendingLaunch>& pending) {
    for (const PendingLaunch& launch : pending) {
        const auto launched = launchWrapper(wrapperPath, launch.attemptDir, launch.job);
        if (!launched) {
            std::fprintf(stderr, "scheduler: %s failed to start: %s\n", launch.attemptId.c_str(),
                         launched.error().c_str());
            std::lock_guard<std::mutex> lock(g_queueMutex);
            (void)recordState(registry, launch.attemptId, "START_FAIL");
            continue;
        }
        std::printf("scheduler: started %s\n", launch.attemptId.c_str());
        std::fflush(stdout);
    }
}

/// File in an attempt directory that holds the last state written to the event log.
constexpr const char* kLoggedStateFile = "logged_state";

/**
 * @brief Logs a state transition: records the state in the attempt directory, then appends the event.
 * @details The record is written first. If the agent stops in between, the next start finds a record that
 *          differs from the state file and logs the state again (see ensureLoggedStates()).
 * @return Nothing, or the reason the transition could not be logged.
 */
std::expected<void, std::string> logTransition(const std::filesystem::path& attemptDir, std::string_view attemptId,
                                               std::string_view state, std::optional<peacock::EventLog>& eventLog,
                                               std::mutex& eventsMutex) {
    if (auto written = peacock::writeFileAtomic(attemptDir / kLoggedStateFile, state); !written) {
        return std::unexpected("cannot record logged state: " + written.error());
    }
    const std::string payload = peacock::eventPayload(attemptId, state, epochMilliseconds());
    std::lock_guard<std::mutex> lock(eventsMutex);
    const auto appended = eventLog->append(payload);
    if (!appended) {
        return std::unexpected("event not logged: " + appended.error().message);
    }
    return {};
}

/**
 * @brief Makes sure the event log ends with the state each attempt holds.
 * @details A stop between the event record and the state write leaves a record that the state file does
 *          not confirm, or a state with no event. Both are repaired here by logging the state the attempt
 *          holds now. An attempt with no record predates event delivery: its state is adopted, not sent.
 *          Caller holds g_queueMutex.
 */
void ensureLoggedStates(peacock::RunRegistry& registry, std::optional<peacock::EventLog>& eventLog,
                        std::mutex& eventsMutex) {
    const auto runs = registry.list();
    if (!runs) {
        std::fprintf(stderr, "event log check: %s\n", runs.error().message.c_str());
        return;
    }
    for (const auto& run : *runs) {
        if (run.state == "STARTING" || run.state == "ORPHANED_START") {
            continue;  // no state yet: nothing to log
        }
        const std::filesystem::path attemptDir = registry.root() / run.attemptId;
        std::ifstream in(attemptDir / kLoggedStateFile, std::ios::binary);
        if (!in) {
            (void)peacock::writeFileAtomic(attemptDir / kLoggedStateFile, run.state);
            continue;
        }
        const std::string logged((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        if (logged == run.state) {
            continue;
        }
        if (auto repaired = logTransition(attemptDir, run.attemptId, run.state, eventLog, eventsMutex); !repaired) {
            std::fprintf(stderr, "event log check: %s for %s: %s\n", run.state.c_str(), run.attemptId.c_str(),
                         repaired.error().c_str());
            std::fflush(stderr);
        }
    }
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
                     "usage: %s [port] --cert CERT.pem --key KEY.pem --client-ca CA.pem [--runs-dir DIR] "
                     "[--orphan-timeout SECONDS] [--poll-ms MILLISECONDS] "
                     "[--max-jobs N] [--aging-minutes M] [--reserve-after-minutes M] "
                     "[--central HOST:PORT --central-ca CA.pem --central-cert CERT.pem --central-key KEY.pem "
                     "--agent-id ID] [--tags a,b] [--identity-dir DIR] [--events-file FILE] "
                     "(TLS and client certificates are required; peacock_wrapper must sit next to the agent)\n",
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

    // The client CA makes the handshake require a certificate issued by it (mutual TLS). A client
    // without such a certificate is refused before any HTTP request is read.
    httplib::SSLServer server(options.certPath.c_str(), options.keyPath.c_str(), options.clientCaPath.c_str());
    if (!server.is_valid()) {
        std::fprintf(stderr, "cannot load certificate %s, key %s or client CA %s\n",
                     options.certPath.c_str(), options.keyPath.c_str(), options.clientCaPath.c_str());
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

    // Every state change is logged before it is applied, so the dispatcher hears about each state the agent
    // holds. The log is opened before reconciliation, which may change states too.
    std::mutex eventsMutex;
    std::optional<peacock::EventLog> eventLog;
    const bool deliverEvents = !options.centralAddress.empty();
    std::string streamId;
    if (deliverEvents) {
        // The stream identifies this log to the dispatcher. A log that is missing starts a new stream, so the
        // dispatcher never mixes its sequence numbers with an older log's (see EventSender).
        const std::filesystem::path streamFile = options.eventsFile + ".stream";
        std::error_code ec;
        const bool logPresent = std::filesystem::exists(options.eventsFile, ec);
        if (!logPresent || !std::filesystem::exists(streamFile, ec)) {
            streamId = peacock::newIdentifier();
            if (auto saved = peacock::writeFileAtomic(streamFile, streamId); !saved) {
                std::fprintf(stderr, "cannot record event stream %s: %s\n", streamFile.c_str(), saved.error().c_str());
                return 1;
            }
        } else {
            std::ifstream in(streamFile, std::ios::binary);
            streamId.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
        }
        auto opened = peacock::EventLog::open(options.eventsFile);
        if (!opened) {
            std::fprintf(stderr, "cannot open event log %s: %s\n", options.eventsFile.c_str(),
                         opened.error().message.c_str());
            return 1;
        }
        eventLog.emplace(std::move(*opened));
        registry.setStateObserver([&registry, &eventLog, &eventsMutex](std::string_view attemptId,
                                                                       std::string_view state)
                                      -> std::expected<void, std::string> {
            return logTransition(registry.root() / std::string(attemptId), attemptId, state, eventLog, eventsMutex);
        });
    }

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
    if (deliverEvents) {
        std::lock_guard<std::mutex> lock(g_queueMutex);
        ensureLoggedStates(registry, eventLog, eventsMutex);
    }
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

        std::lock_guard<std::mutex> lock(g_queueMutex);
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
        if (state == "QUEUED") {
            // Never launched: the job is closed here and nothing will run for it.
            if (auto done = registry.setState(attemptId, "CANCELLED"); !done) {
                res.status = 500;
                res.set_content(errorBody("cannot record cancel: " + done.error().message), "application/json");
                return;
            }
            res.status = 200;
            res.set_content(R"({"attemptId":")" + attemptId + R"(","cancel":"done","state":"CANCELLED"})",
                            "application/json");
            return;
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

    server.Get("/capacity", [&registry, &options](const httplib::Request&, httplib::Response& res) {
        std::lock_guard<std::mutex> lock(g_queueMutex);
        const auto body = capacityJson(registry, options);
        if (!body) {
            res.status = 500;
            res.set_content(R"({"error":"cannot read capacity"})", "application/json");
            return;
        }
        res.set_content(*body, "application/json");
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
        const auto spec = peacock::parseDispatchSpec(req.body);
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

        // A job that can never fit is refused now: queuing it would block the queue forever.
        const auto memory = peacock::readMemoryInfo();
        if (!memory) {
            res.status = 500;
            res.set_content(errorBody("cannot read memory figures: " + memory.error()), "application/json");
            return;
        }
        if (spec->ramMb > memory->totalMb - peacock::memoryMarginMb(memory->totalMb)) {
            res.status = 400;
            res.set_content(errorBody("the job needs more memory than this agent can give"), "application/json");
            return;
        }

        std::lock_guard<std::mutex> lock(g_queueMutex);
        // No queue on the agent: a new attempt is admitted only if it can start now. A repeated request for
        // an attempt that already exists is not a new admission, so it skips the check and gets the stored state.
        const auto known = attemptExists(registry, attemptId);
        if (!known) {
            const auto fits = admissionFits(registry, options, spec->ramMb);
            if (!fits) {
                res.status = 500;
                res.set_content(errorBody("cannot read capacity: " + fits.error()), "application/json");
                return;
            }
            if (!*fits) {
                res.status = 503;
                res.set_content(R"({"error":"no capacity now","reason":"NO_CAPACITY"})", "application/json");
                return;
            }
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
        std::string state = result->state;
        if (result->outcome == peacock::StartOutcome::Created) {
            // Admitted once: the job is recorded as QUEUED and the scheduler launches it later.
            // The spec is written before the state, so a QUEUED attempt always has its spec.
            const std::filesystem::path attemptDir = std::filesystem::path(options.runsDir) / attemptId;
            const peacock::AttemptSpec queuedSpec{*spec, epochMilliseconds()};
            const auto written = peacock::writeFileAtomic(attemptDir / peacock::kAttemptSpecFile,
                                                          peacock::serializeAttemptSpec(queuedSpec));
            const bool queued = written.has_value() && registry.setState(attemptId, "QUEUED").has_value();
            if (!queued) {
                (void)registry.setState(attemptId, "START_FAIL");
                res.status = 500;
                res.set_content(errorBody("cannot queue job"), "application/json");
                return;
            }
            state = "QUEUED";
        }
        const auto [name, status] = describeOutcome(result->outcome);
        res.status = status;
        res.set_content(R"({"attemptId":")" + attemptId + R"(","outcome":")" + name +
                            R"(","state":")" + state + R"("})",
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

    // Delivery to the dispatcher runs in its own thread and never blocks a run or a request.
    std::atomic<bool> senderStop{false};
    std::thread sender;
    // Lives for the whole run: the sender signs every request with it.
    std::optional<peacock::AgentIdentity> identity;
    if (deliverEvents) {
        auto loaded = peacock::AgentIdentity::loadOrCreate(options.identityDir, options.agentId);
        if (!loaded) {
            std::fprintf(stderr, "%s\n", loaded.error().c_str());
            return 1;
        }
        identity = std::move(*loaded);
        const auto colon = options.centralAddress.rfind(':');
        peacock::CentralSettings settings;
        settings.endpoint.host = options.centralAddress.substr(0, colon);
        settings.endpoint.port = std::atoi(options.centralAddress.c_str() + colon + 1);
        settings.endpoint.caPath = options.centralCaPath;
        settings.endpoint.certPath = options.centralCertPath;
        settings.endpoint.keyPath = options.centralKeyPath;
        settings.agentId = options.agentId;
        settings.streamId = streamId;
        settings.epochFile = options.eventsFile + ".epoch";
        settings.token = [&identity] { return identity->issueToken(std::chrono::system_clock::now()); };
        // The dispatcher must hold this agent's key before it accepts events. Waiting here delays the start of
        // the agent's service until the operator has allowed it; the delay is bounded.
        const auto enrolled = peacock::enrollWithCentral(settings.endpoint, *identity, std::chrono::seconds{600},
                                                         std::chrono::milliseconds{2000});
        if (!enrolled) {
            std::fprintf(stderr, "cannot enroll with %s: %s\n", options.centralAddress.c_str(), enrolled.error().c_str());
            return 1;
        }
        // Taken from the state files under the queue lock, so no transition is half applied; the base is the
        // last event logged, and every state change happens under that same lock.
        peacock::SnapshotProvider snapshot = [&registry, &eventLog, &eventsMutex]()
            -> std::expected<peacock::Snapshot, std::string> {
            std::lock_guard<std::mutex> queue(g_queueMutex);
            const auto runs = registry.list();
            if (!runs) {
                return std::unexpected(runs.error().message);
            }
            peacock::Snapshot taken;
            {
                std::lock_guard<std::mutex> lock(eventsMutex);
                taken.baseSeq = eventLog->lastSeq();
            }
            taken.statesJson = "[";
            bool first = true;
            for (const auto& run : *runs) {
                if (run.state == "STARTING" || run.state == "ORPHANED_START") {
                    continue;
                }
                if (!first) {
                    taken.statesJson += ',';
                }
                first = false;
                taken.statesJson += R"({"attemptId":")" + jsonEscape(run.attemptId) + R"(","state":")" +
                                    jsonEscape(run.state) + R"("})";
            }
            taken.statesJson += "]";
            return taken;
        };
        sender = std::thread([&eventLog, &eventsMutex, &senderStop, settings, snapshot] {
            peacock::EventSender(*eventLog, eventsMutex, settings, snapshot).run(senderStop);
        });
    }

    // Real-time state: recompute non-final attempts from their wrapper files. This
    // thread is the only writer of states after startup; the HTTP handlers only read
    // them and create new attempts.
    // Real-time state and scheduling: the monitor recomputes non-final attempts from their wrapper
    // files, then chooses the queued jobs that fit. It holds g_queueMutex only for the recomputation
    // and the choice, so admission and cancel never see a half-updated queue. The launches run after
    // the lock is released, because each one can take up to the launch timeout.
    std::thread monitor([&registry, &options, &wrapperPath, &eventLog, &eventsMutex, deliverEvents] {
        while (!g_monitorStop.load()) {
            std::vector<PendingLaunch> pending;
            {
                std::lock_guard<std::mutex> lock(g_queueMutex);
                const auto report = peacock::reconcileRuns(registry, peacock::linuxProcessStartTime);
                if (!report) {
                    std::fprintf(stderr, "state monitor: %s\n", report.error().message.c_str());
                } else if (report->updated > 0) {
                    std::printf("state monitor: %zu attempt(s) updated\n", report->updated);
                    std::fflush(stdout);
                }
                if (deliverEvents) {
                    ensureLoggedStates(registry, eventLog, eventsMutex);
                }
                pending = planDispatch(registry, options);
            }
            runLaunches(registry, wrapperPath, pending);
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
    senderStop = true;
    if (sender.joinable()) {
        sender.join();
    }
    return 0;
}
