/**
 * @file main.cpp
 * @brief Receiving end of the agent event stream: stores each agent's events once and acknowledges them.
 *
 * Serves over mutual TLS: `GET /health`; `POST /events` (agent batches and snapshots, authenticated by an agent
 * token); `POST /enroll` (an agent registers its public key, proving it holds the private key); and, for the
 * operator only, `POST /allow` and `POST /revoke`, which need the admin token. See Trust for the rules.
 *
 * The trust record lives in `--db` (SQLite). Revocation is `kid` (default: removing an agent's key stops all its
 * tokens) or `jti` (single tokens are refused by identifier until they expire); the mode is stored in the
 * database and a database made in one mode is refused in the other.
 *
 * `POST /events` carries either a batch, `{"agentId": ..., "events": [{"seq": N, "event": {...}}, ...]}`, or a
 * snapshot, `{"agentId": ..., "snapshot": {"baseSeq": B, "states": [{"attemptId": ..., "state": ...}, ...]}}`.
 * A batch is stored in the journal of that agent (see EventJournal): a repeated item is ignored, and an item
 * that skips a sequence number stops the batch. A snapshot replaces the journal with one that starts after B
 * and keeps the states in `<agentId>.snapshot`; the agent sends one when the receiver has lost its database.
 *
 * Every answer has the form `{"ackedSeq": W, "gap": G, "epoch": E, "stream": S}`. S is the stream the
 * journal belongs to: when it differs from the request's, the batch was refused and the agent sends a snapshot. W is the highest sequence number stored
 * for the agent, so the agent knows what it may drop from its log. E identifies this receiver's database: it
 * is created when the journal directory is first used, kept in `epoch`, and changes when the database is lost.
 *
 * Usage: `peacock_central PORT --cert CERT.pem --key KEY.pem --client-ca CA.pem --admin-token-file FILE
 *         [--journal-dir DIR] [--db FILE] [--revocation kid|jti] [--drop-replies N]`
 *
 * `--drop-replies N` is a test hook: the first N requests are stored, but their answer is replaced by `503`,
 * which makes the agent send them again.
 *
 * Exit status: 0 on normal shutdown, 2 on invalid arguments or unusable TLS or admin token files, 1 if the port
 * cannot be bound, the journal directory cannot be used, or the trust database cannot be opened.
 */
#include <httplib.h>

#include "Peacock/AtomicFile.hpp"
#include "Peacock/AgentClient.hpp"
#include "Peacock/Placement.hpp"
#include "Peacock/EventJournal.hpp"
#include "Peacock/JobSpec.hpp"
#include "Peacock/RunStore.hpp"
#include "Peacock/Trust.hpp"

#include <TK4CPP/JSON/Json.h>
#include <TK4CPP/JSON/Value.h>

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <expected>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <optional>
#include <format>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

constexpr const char* kHost = "127.0.0.1";
constexpr int kDefaultPort = 9443;

/// Set from the signal handler; only sig_atomic_t is written there.
volatile std::sig_atomic_t g_shutdownRequested = 0;

/**
 * @brief Records that a termination signal was received.
 */
void onShutdownSignal(int /*signal*/) {
    g_shutdownRequested = 1;
}

/**
 * @brief Command-line settings.
 */
struct Options {
    int port = kDefaultPort;                     ///< TCP port on 127.0.0.1.
    std::string certPath;                        ///< PEM certificate; required.
    std::string keyPath;                         ///< PEM private key; required.
    std::string clientCaPath;                    ///< PEM CA that signs the agents' certificates; required.
    std::string journalDir = "peacock-journal";  ///< Database: one journal and snapshot per agent, plus the epoch.
    std::string dbPath = "peacock-trust.db";     ///< SQLite file of the trust record.
    std::string revocation = "kid";              ///< `kid` or `jti`; see Trust.
    std::string adminTokenPath;                  ///< File with the operator's token; required.
    long dropReplies = 0;                        ///< Test hook: answers to withhold after storing.
    std::string runsDbPath = "peacock-runs.db";       ///< SQLite file of the runs and their attempts.
    std::string templatesDir = "peacock-templates";   ///< Root of the job templates (the dispatcher expands them).
    std::vector<std::pair<std::string, std::string>> agents;  ///< (agent id, HOST:PORT) of each agent driven.
    long capacityMilliseconds = 2000;                 ///< Interval between two GET /capacity polls of an agent.
    long silenceMilliseconds = 7200000;               ///< Silence after which an agent is UNREACHABLE (2 h).
    long maxAttempts = 3;                             ///< Attempts a run may use before it becomes INFRA.
    std::string agentCaPath;                          ///< PEM CA that signed the agent's server certificate.
    std::string agentCertPath;                        ///< PEM client certificate presented to the agent.
    std::string agentKeyPath;                         ///< PEM private key of agentCertPath.
    long dispatchMilliseconds = 1000;                 ///< Interval of the dispatch loop.
    long maxStartFailures = 3;                        ///< Start failures after which a run is INFRA.
};

/**
 * @brief Parses the command line.
 * @return true if the arguments are valid and the TLS files are given.
 */
bool parseArgs(int argc, char** argv, Options& out) {
    bool portSeen = false;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--cert" || arg == "--key" || arg == "--client-ca" || arg == "--journal-dir" ||
            arg == "--drop-replies" || arg == "--db" || arg == "--revocation" || arg == "--admin-token-file" ||
            arg == "--runs-db" || arg == "--templates-dir" || arg == "--agent" ||
            arg == "--agent-ca" || arg == "--agent-cert" || arg == "--agent-key" || arg == "--dispatch-ms" ||
            arg == "--max-start-failures" || arg == "--capacity-ms" || arg == "--silence-ms" ||
            arg == "--max-attempts") {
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
            } else if (arg == "--journal-dir") {
                out.journalDir = value;
            } else if (arg == "--db") {
                out.dbPath = value;
            } else if (arg == "--revocation") {
                out.revocation = value;
            } else if (arg == "--admin-token-file") {
                out.adminTokenPath = value;
            } else if (arg == "--runs-db") {
                out.runsDbPath = value;
            } else if (arg == "--templates-dir") {
                out.templatesDir = value;
            } else if (arg == "--agent") {
                const auto eq = value.find('=');
                if (eq == std::string::npos || eq == 0 || eq + 1 == value.size()) {
                    return false;  // expected ID=HOST:PORT
                }
                out.agents.emplace_back(value.substr(0, eq), value.substr(eq + 1));
            } else if (arg == "--agent-ca") {
                out.agentCaPath = value;
            } else if (arg == "--agent-cert") {
                out.agentCertPath = value;
            } else if (arg == "--agent-key") {
                out.agentKeyPath = value;
            } else {
                char* end = nullptr;
                const long number = std::strtol(value.c_str(), &end, 10);
                if (end == value.c_str() || *end != '\0' || number < 0) {
                    return false;
                }
                if (arg == "--dispatch-ms") {
                    if (number < 10) {
                        return false;
                    }
                    out.dispatchMilliseconds = number;
                } else if (arg == "--capacity-ms") {
                    if (number < 100) {
                        return false;
                    }
                    out.capacityMilliseconds = number;
                } else if (arg == "--silence-ms") {
                    if (number < 100) {
                        return false;
                    }
                    out.silenceMilliseconds = number;
                } else if (arg == "--max-attempts") {
                    if (number < 1) {
                        return false;
                    }
                    out.maxAttempts = number;
                } else if (arg == "--max-start-failures") {
                    if (number < 1) {
                        return false;
                    }
                    out.maxStartFailures = number;
                } else {
                    out.dropReplies = number;
                }
            }
        } else if (!portSeen) {
            char* end = nullptr;
            const long port = std::strtol(arg.c_str(), &end, 10);
            if (end == arg.c_str() || *end != '\0' || port < 1 || port > 65535) {
                return false;
            }
            out.port = static_cast<int>(port);
            portSeen = true;
        } else {
            return false;
        }
    }
    if (!out.agents.empty() && (out.agentCaPath.empty() || out.agentCertPath.empty() || out.agentKeyPath.empty())) {
        return false;  // dispatching needs the agent's name and the certificates to call it
    }
    return !out.certPath.empty() && !out.keyPath.empty() && !out.clientCaPath.empty() && !out.adminTokenPath.empty();
}

/**
 * @brief One batch item, decoded from the request.
 */
struct Item {
    std::uint64_t seq = 0;  ///< Sequence number assigned by the agent.
    std::string payload;    ///< Event object as one line of JSON.
};

/**
 * @brief A decoded request: a batch of events, or a snapshot.
 */
struct Request {
    std::string agentId;                 ///< Agent that sent the request.
    std::string stream;                  ///< Identifier of the agent's event stream.
    bool snapshot = false;               ///< true for a snapshot, false for a batch.
    std::vector<Item> items;             ///< Events of a batch.
    std::uint64_t baseSeq = 0;           ///< Snapshot: last sequence number the snapshot covers.
    std::string states;                  ///< Snapshot: the states, as a JSON array.
};

/**
 * @brief Looks up a member of a JSON object.
 * @return The member, or nullptr if it is absent.
 */
const TK4CPP::JSON::Value* member(const TK4CPP::JSON::Value::Object& object, const char* name) {
    const auto it = object.find(name);
    return it == object.end() ? nullptr : &it->second;
}

/**
 * @brief Decodes a batch: `{"agentId": ..., "events": [{"seq": N, "event": {...}}, ...]}`.
 */
std::expected<Request, std::string> parseEvents(const TK4CPP::JSON::Value::Object& object, const std::string& agentId) {
    const TK4CPP::JSON::Value* events = member(object, "events");
    if (events == nullptr) {
        return std::unexpected("events is missing");
    }
    const auto array = events->asArray();
    if (!array) {
        return std::unexpected("events must be an array");
    }
    Request request;
    request.agentId = agentId;
    for (const TK4CPP::JSON::Value& element : array->get()) {
        const auto entry = element.asObject();
        if (!entry) {
            return std::unexpected("each event must be an object");
        }
        const TK4CPP::JSON::Value* seq = member(entry->get(), "seq");
        const TK4CPP::JSON::Value* event = member(entry->get(), "event");
        if (seq == nullptr || event == nullptr) {
            return std::unexpected("each event needs seq and event");
        }
        const auto number = seq->asInt64();
        if (!number || *number < 1) {
            return std::unexpected("seq must be a positive integer");
        }
        if (!event->isObject()) {
            return std::unexpected("event must be an object");
        }
        request.items.push_back(Item{static_cast<std::uint64_t>(*number), TK4CPP::JSON::serialize(*event)});
    }
    return request;
}

/**
 * @brief Decodes a snapshot: `{"baseSeq": B, "states": [{"attemptId": ..., "state": ...}, ...]}`.
 */
std::expected<Request, std::string> parseSnapshot(const TK4CPP::JSON::Value::Object& object, const std::string& agentId) {
    const TK4CPP::JSON::Value* snapshot = member(object, "snapshot");
    if (snapshot == nullptr || !snapshot->isObject()) {
        return std::unexpected("snapshot must be an object");
    }
    const auto body = snapshot->asObject();
    const TK4CPP::JSON::Value* base = member(body->get(), "baseSeq");
    const TK4CPP::JSON::Value* states = member(body->get(), "states");
    if (base == nullptr || states == nullptr) {
        return std::unexpected("snapshot needs baseSeq and states");
    }
    const auto number = base->asInt64();
    if (!number || *number < 0) {
        return std::unexpected("baseSeq must be a non-negative integer");
    }
    const auto list = states->asArray();
    if (!list) {
        return std::unexpected("states must be an array");
    }
    for (const TK4CPP::JSON::Value& element : list->get()) {
        const auto entry = element.asObject();
        if (!entry) {
            return std::unexpected("each state must be an object");
        }
        const TK4CPP::JSON::Value* attempt = member(entry->get(), "attemptId");
        const TK4CPP::JSON::Value* state = member(entry->get(), "state");
        if (attempt == nullptr || state == nullptr || !attempt->isString() || !state->isString()) {
            return std::unexpected("each state needs attemptId and state as strings");
        }
    }
    Request request;
    request.agentId = agentId;
    request.snapshot = true;
    request.baseSeq = static_cast<std::uint64_t>(*number);
    request.states = TK4CPP::JSON::serialize(*states);
    return request;
}

/**
 * @brief Decodes a request body.
 * @return The request, or a message describing the first problem.
 */
std::expected<Request, std::string> parseRequest(const std::string& body) {
    const auto root = TK4CPP::JSON::parse(body);
    if (!root) {
        return std::unexpected("body is not valid JSON");
    }
    const auto object = root->asObject();
    if (!object) {
        return std::unexpected("body must be a JSON object");
    }
    const TK4CPP::JSON::Value* agent = member(object->get(), "agentId");
    if (agent == nullptr) {
        return std::unexpected("agentId is missing");
    }
    const auto agentId = agent->asString();
    if (!agentId || !peacock::isValidAgentId(*agentId)) {
        return std::unexpected("agentId must be 1 to 64 characters from [A-Za-z0-9_-]");
    }
    const TK4CPP::JSON::Value* streamValue = member(object->get(), "stream");
    if (streamValue == nullptr) {
        return std::unexpected("stream is missing");
    }
    const auto stream = streamValue->asString();
    if (!stream || !peacock::isValidAgentId(*stream)) {
        return std::unexpected("stream must be an identifier of 1 to 64 characters");
    }
    auto request = member(object->get(), "snapshot") != nullptr
                       ? parseSnapshot(object->get(), *agentId)
                       : parseEvents(object->get(), *agentId);
    if (request) {
        request->stream = *stream;
    }
    return request;
}

/**
 * @brief Result of storing a request.
 */
struct Stored {
    std::uint64_t watermark = 0;  ///< Highest sequence number stored for the agent.
    bool gap = false;             ///< A batch stopped at a sequence number that skipped some.
    std::string stream;           ///< Stream the journal belongs to. Differs from the request's when refused.
};

/**
 * @brief Journals of all agents, opened on first use, and their snapshots.
 */
class Journals {
public:
    explicit Journals(std::filesystem::path dir) : dir_(std::move(dir)) {}

    /**
     * @brief Stores a request. Every access is serialised, so journals are never written concurrently.
     * @details A batch belongs to the stream the journal holds. A batch of another stream is refused and
     *          nothing is stored: the agent answers with a snapshot, which takes the journal over.
     */
    std::expected<Stored, std::string> store(const Request& request) {
        std::lock_guard<std::mutex> lock(mutex_);
        auto entry = entryFor(request.agentId);
        if (!entry) {
            return std::unexpected(entry.error());
        }
        Entry& journal = **entry;
        if (request.snapshot) {
            const std::string content = R"({"baseSeq":)" + std::to_string(request.baseSeq) +
                                        R"(,"states":)" + request.states + "}";
            if (auto saved = peacock::writeFileAtomic(dir_ / (request.agentId + ".snapshot"), content); !saved) {
                return std::unexpected("cannot write snapshot: " + saved.error());
            }
            if (auto rebased = journal.journal.rebase(request.baseSeq); !rebased) {
                return std::unexpected("cannot restart journal: " + rebased.error().message);
            }
            if (auto adopted = adoptStream(request.agentId, journal, request.stream); !adopted) {
                return std::unexpected(adopted.error());
            }
            return Stored{journal.journal.watermark(), false, journal.stream};
        }
        if (!journal.stream.empty() && journal.stream != request.stream) {
            return Stored{journal.journal.watermark(), false, journal.stream};
        }
        if (auto adopted = adoptStream(request.agentId, journal, request.stream); !adopted) {
            return std::unexpected(adopted.error());
        }
        for (const Item& item : request.items) {
            const auto outcome = journal.journal.accept(item.seq, item.payload);
            if (!outcome) {
                return std::unexpected("cannot store event: " + outcome.error().message);
            }
            if (*outcome == peacock::JournalOutcome::Gap) {
                return Stored{journal.journal.watermark(), true, journal.stream};
            }
        }
        return Stored{journal.journal.watermark(), false, journal.stream};
    }

private:
    /// A journal and the stream it belongs to.
    struct Entry {
        peacock::EventJournal journal;  ///< Stored events of the agent.
        std::string stream;             ///< Stream identifier; empty until the first batch or snapshot.
    };

    /**
     * @brief Returns the entry of an agent, opening its journal and reading its stream on first use.
     */
    std::expected<Entry*, std::string> entryFor(const std::string& agentId) {
        auto found = journals_.find(agentId);
        if (found == journals_.end()) {
            auto opened = peacock::EventJournal::open(dir_ / (agentId + ".journal"));
            if (!opened) {
                return std::unexpected("cannot open journal: " + opened.error().message);
            }
            std::string stream;
            std::ifstream in(dir_ / (agentId + ".stream"), std::ios::binary);
            if (in) {
                stream.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
            }
            found = journals_.emplace(agentId, Entry{std::move(*opened), stream}).first;
        }
        return &found->second;
    }

    /**
     * @brief Records the stream a journal belongs to, on disk and in memory.
     */
    std::expected<void, std::string> adoptStream(const std::string& agentId, Entry& entry, const std::string& stream) {
        if (entry.stream == stream) {
            return {};
        }
        if (auto saved = peacock::writeFileAtomic(dir_ / (agentId + ".stream"), stream); !saved) {
            return std::unexpected("cannot record stream: " + saved.error());
        }
        entry.stream = stream;
        return {};
    }

    std::filesystem::path dir_;
    std::mutex mutex_;
    std::map<std::string, Entry> journals_;
};

/**
 * @brief Returns the epoch of the database, creating a new one if the journal directory has none.
 * @return The epoch text, or an error message.
 */
std::expected<std::string, std::string> loadOrCreateEpoch(const std::filesystem::path& dir) {
    const std::filesystem::path file = dir / "epoch";
    std::error_code ec;
    if (std::filesystem::exists(file, ec)) {
        std::ifstream in(file, std::ios::binary);
        std::string epoch((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        if (!epoch.empty()) {
            return epoch;
        }
    }
    const std::string epoch = peacock::newIdentifier();
    if (auto written = peacock::writeFileAtomic(file, epoch); !written) {
        return std::unexpected("cannot write epoch: " + written.error());
    }
    return epoch;
}

/**
 * @brief Escapes a text for a JSON string literal.
 */
std::string jsonQuote(const std::string& text) {
    std::string out = "\"";
    for (const char c : text) {
        if (c == '"' || c == '\\') {
            out.push_back('\\');
        }
        out.push_back(c);
    }
    out.push_back('"');
    return out;
}

/**
 * @brief Reads a secret file: its text without the trailing line break.
 */
std::expected<std::string, std::string> readSecret(const std::filesystem::path& file) {
    std::ifstream in(file, std::ios::binary);
    if (!in) {
        return std::unexpected("cannot read " + file.string());
    }
    std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    while (!text.empty() && (text.back() == '\n' || text.back() == '\r')) {
        text.pop_back();
    }
    if (text.empty()) {
        return std::unexpected(file.string() + " is empty");
    }
    return text;
}

/**
 * @brief Compares two secrets in time that does not depend on where they differ.
 */
bool sameSecret(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) {
        return false;
    }
    unsigned char difference = 0;
    for (std::size_t i = 0; i < a.size(); ++i) {
        difference |= static_cast<unsigned char>(a[i]) ^ static_cast<unsigned char>(b[i]);
    }
    return difference == 0;
}

/**
 * @brief Returns the token of an `Authorization: Bearer` header, or an empty string.
 */
std::string bearerToken(const httplib::Request& req) {
    const std::string header = req.get_header_value("Authorization");
    constexpr std::string_view prefix = "Bearer ";
    if (header.size() <= prefix.size() || header.compare(0, prefix.size(), prefix) != 0) {
        return {};
    }
    return header.substr(prefix.size());
}

/**
 * @brief Writes a JSON error answer.
 */
void sendError(httplib::Response& res, int status, const std::string& message) {
    res.status = status;
    res.set_content(R"({"error":)" + jsonQuote(message) + "}", "application/json");
}

/**
 * @brief Reads the string members of a JSON object body; every name must be present.
 * @return Member name to value, or a message describing the first problem.
 */
std::expected<std::map<std::string, std::string>, std::string> stringMembers(const std::string& body,
                                                                            std::initializer_list<const char*> names) {
    const auto root = TK4CPP::JSON::parse(body);
    if (!root) {
        return std::unexpected("body is not valid JSON");
    }
    const auto object = root->asObject();
    if (!object) {
        return std::unexpected("body must be a JSON object");
    }
    std::map<std::string, std::string> out;
    for (const char* name : names) {
        const TK4CPP::JSON::Value* value = member(object->get(), name);
        if (value == nullptr) {
            return std::unexpected(std::string(name) + " is missing");
        }
        const auto text = value->asString();
        if (!text) {
            return std::unexpected(std::string(name) + " must be a string");
        }
        out[name] = *text;
    }
    return out;
}

}  // namespace

/**
 * @brief Runs the receiving end until a termination signal.
 */
/**
 * @brief Milliseconds since the Unix epoch.
 */
std::int64_t epochMilliseconds() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

/**
 * @brief A string member of a JSON object, or std::nullopt when it is missing or not a string.
 */
std::optional<std::string> stringMember(const TK4CPP::JSON::Value::Object& object, const char* name) {
    const TK4CPP::JSON::Value* value = member(object, name);
    if (value == nullptr) {
        return std::nullopt;
    }
    const auto text = value->asString();
    if (!text) {
        return std::nullopt;
    }
    return *text;
}

/**
 * @brief Applies the states an agent reported to the run store: the events of a batch, then a snapshot if any.
 * @details Applying is idempotent, so an event that is delivered again changes nothing. The events are applied
 *          before they are stored, so a failure here leaves them unacknowledged and the agent sends them again.
 */
std::expected<void, std::string> applyEventStates(peacock::RunStore& runs, const Request& request,
                                                  std::int64_t maxStartFailures) {
    for (const Item& item : request.items) {
        const auto event = TK4CPP::JSON::parse(item.payload);
        if (!event) {
            return std::unexpected("event payload is not JSON");
        }
        const auto object = event->asObject();
        if (!object) {
            return std::unexpected("event payload is not an object");
        }
        const auto attemptId = stringMember(object->get(), "attemptId");
        const auto state = stringMember(object->get(), "state");
        if (!attemptId || !state) {
            return std::unexpected("event needs attemptId and state");
        }
        if (auto done = runs.applyAgentState(request.agentId, *attemptId, *state, maxStartFailures); !done) {
            return std::unexpected(done.error());
        }
    }
    if (request.snapshot) {
        const auto states = TK4CPP::JSON::parse(request.states);
        if (!states) {
            return std::unexpected("snapshot states are not JSON");
        }
        const auto list = states->asArray();
        if (!list) {
            return std::unexpected("snapshot states are not an array");
        }
        for (const TK4CPP::JSON::Value& element : list->get()) {
            const auto entry = element.asObject();
            if (!entry) {
                return std::unexpected("each snapshot state must be an object");
            }
            const auto attemptId = stringMember(entry->get(), "attemptId");
            const auto state = stringMember(entry->get(), "state");
            if (!attemptId || !state) {
                return std::unexpected("each snapshot state needs attemptId and state");
            }
            if (auto done = runs.applyAgentState(request.agentId, *attemptId, *state, maxStartFailures); !done) {
                return std::unexpected(done.error());
            }
        }
    }
    return {};
}

/**
 * @brief One agent as the dispatcher drives it: its client, and its last answer to GET /capacity.
 */
struct FleetMember {
    std::string id;                                    ///< Identifier of the agent.
    std::unique_ptr<peacock::AgentClient> client;      ///< Mutual TLS client for the agent.
    peacock::AgentCapacity capacity;                   ///< Last good capacity answer (valid when lastSeenMs > 0).
    std::int64_t lastSeenMs = 0;                       ///< Time of the last good answer; 0: never answered.
    std::int64_t lastPollMs = 0;                       ///< Time of the last poll, good or not.
};
using Fleet = std::vector<std::unique_ptr<FleetMember>>;

/// Guards the capacity and timing fields of the fleet members, which the HTTP routes read.
std::mutex g_fleetMutex;

/**
 * @brief The fleet member with this id, or nullptr.
 */
FleetMember* findMember(Fleet& fleet, const std::string& id) {
    for (auto& member : fleet) {
        if (member->id == id) {
            return member.get();
        }
    }
    return nullptr;
}

/**
 * @brief An optional integer member of a JSON object.
 */
std::optional<std::int64_t> intMember(const TK4CPP::JSON::Value::Object& object, const char* name) {
    const TK4CPP::JSON::Value* value = member(object, name);
    if (value == nullptr) {
        return std::nullopt;
    }
    const auto number = value->asInt64();
    if (!number) {
        return std::nullopt;
    }
    return *number;
}

/**
 * @brief An optional floating-point member of a JSON object.
 */
std::optional<double> doubleMember(const TK4CPP::JSON::Value::Object& object, const char* name) {
    const TK4CPP::JSON::Value* value = member(object, name);
    if (value == nullptr) {
        return std::nullopt;
    }
    const auto number = value->asDouble();
    if (!number) {
        return std::nullopt;
    }
    return *number;
}

/**
 * @brief An optional array-of-strings member of a JSON object.
 */
std::optional<std::vector<std::string>> tagsMember(const TK4CPP::JSON::Value::Object& object, const char* name) {
    const TK4CPP::JSON::Value* value = member(object, name);
    if (value == nullptr) {
        return std::nullopt;
    }
    const auto array = value->asArray();
    if (!array) {
        return std::nullopt;
    }
    std::vector<std::string> tags;
    for (const TK4CPP::JSON::Value& element : array->get()) {
        const auto text = element.asString();
        if (!text) {
            return std::nullopt;
        }
        tags.push_back(*text);
    }
    return tags;
}

/**
 * @brief Decodes an agent's answer to GET /capacity.
 */
std::expected<peacock::AgentCapacity, std::string> parseCapacity(const std::string& body) {
    const auto root = TK4CPP::JSON::parse(body);
    if (!root) {
        return std::unexpected(std::string("capacity answer is not JSON"));
    }
    const auto object = root->asObject();
    if (!object) {
        return std::unexpected(std::string("capacity answer is not an object"));
    }
    const auto id = stringMember(object->get(), "agentId");
    const auto os = stringMember(object->get(), "os");
    const auto cpu = doubleMember(object->get(), "cpuLoad");
    const auto total = intMember(object->get(), "ramTotalMb");
    const auto freeMb = intMember(object->get(), "ramFreeMb");
    const auto slots = intMember(object->get(), "slotsFree");
    const auto tags = tagsMember(object->get(), "tags");
    if (!id || !os || !cpu || !total || !freeMb || !slots || !tags) {
        return std::unexpected(std::string("capacity answer lacks a field"));
    }
    peacock::AgentCapacity capacity;
    capacity.agentId = *id;
    capacity.os = *os;
    capacity.cpuLoad = *cpu;
    capacity.ramTotalMb = *total;
    capacity.ramFreeMb = *freeMb;
    capacity.slotsFree = *slots;
    capacity.tags = *tags;
    return capacity;
}

/**
 * @brief Whether the agent answered recently enough to be considered reachable.
 */
bool isReachable(const FleetMember& member, std::int64_t now, long silenceMilliseconds) {
    return member.lastSeenMs > 0 && now - member.lastSeenMs <= silenceMilliseconds;
}

/**
 * @brief Asks every agent that is due for its capacity. A failed or invalid answer keeps the last good one; the
 *        agent becomes UNREACHABLE only after the silence limit.
 */
void refreshCapacity(Fleet& fleet, long capacityMilliseconds) {
    for (auto& member : fleet) {
        const std::int64_t started = epochMilliseconds();
        {
            std::lock_guard<std::mutex> lock(g_fleetMutex);
            if (started - member->lastPollMs < capacityMilliseconds) {
                continue;
            }
            member->lastPollMs = started;
        }
        const auto reply = member->client->get("/capacity");
        if (!reply || reply->status != 200) {
            std::fprintf(stderr, "capacity %s: no answer\n", member->id.c_str());
            continue;
        }
        const auto capacity = parseCapacity(reply->body);
        if (!capacity) {
            std::fprintf(stderr, "capacity %s: %s\n", member->id.c_str(), capacity.error().c_str());
            continue;
        }
        if (capacity->agentId != member->id) {
            std::fprintf(stderr, "capacity %s: the agent answered as %s\n", member->id.c_str(),
                         capacity->agentId.c_str());
            continue;
        }
        std::lock_guard<std::mutex> lock(g_fleetMutex);
        member->capacity = *capacity;
        member->lastSeenMs = epochMilliseconds();
    }
}

/**
 * @brief What the agent answered to a start call.
 */
enum class Start {
    Accepted,  ///< 200 or 202: the attempt is admitted and confirmed.
    Refused,   ///< 503: no room now; the attempt is closed and the run queues again.
    Rejected,  ///< 400: the agent refused the specification; the run is REJECTED.
    Failed,    ///< No answer or another status: the attempt stays DISPATCHED and is sent again later.
};

/**
 * @brief Records the agent's answer to a start call in the run store.
 */
Start handleStartReply(peacock::RunStore& runs, const peacock::AttemptRecord& attempt,
                       const std::expected<peacock::AgentReply, peacock::AgentError>& reply) {
    if (!reply) {
        std::fprintf(stderr, "dispatch %s: agent unreachable: %s\n", attempt.attemptId.c_str(),
                     reply.error().message.c_str());
        return Start::Failed;
    }
    if (reply->status == 200 || reply->status == 202) {
        (void)runs.confirm(attempt.attemptId);
        return Start::Accepted;
    }
    if (reply->status == 503) {
        (void)runs.closeAttempt(attempt.attemptId, peacock::attempt_state::kRefused, peacock::run_state::kQueued,
                                "NO_CAPACITY");
        return Start::Refused;
    }
    if (reply->status == 400) {
        (void)runs.closeAttempt(attempt.attemptId, peacock::attempt_state::kRejected, peacock::run_state::kRejected,
                                "agent refused the job: " + reply->body);
        return Start::Rejected;
    }
    std::fprintf(stderr, "dispatch %s: agent answered %d\n", attempt.attemptId.c_str(), reply->status);
    return Start::Failed;
}

/**
 * @brief Subtracts what a placed job takes from the agent's share of this round's view.
 */
void takeCapacity(std::vector<peacock::AgentCapacity>& view, const std::string& agentId, std::int64_t ramMb) {
    for (peacock::AgentCapacity& capacity : view) {
        if (capacity.agentId == agentId) {
            capacity.slotsFree -= 1;
            capacity.ramFreeMb -= ramMb;
        }
    }
}

/**
 * @brief Marks an agent as having no room for the rest of this round, in the view and in the fleet.
 * @details Without this, a full agent would be asked again at every tick until the next capacity poll.
 */
void noRoom(std::vector<peacock::AgentCapacity>& view, Fleet& fleet, const std::string& agentId) {
    for (peacock::AgentCapacity& capacity : view) {
        if (capacity.agentId == agentId) {
            capacity.slotsFree = 0;
        }
    }
    std::lock_guard<std::mutex> lock(g_fleetMutex);
    if (FleetMember* member = findMember(fleet, agentId); member != nullptr) {
        member->capacity.slotsFree = 0;
    }
}

/**
 * @brief One round of dispatch over the fleet.
 * @details Refreshes the capacities, resends the starts not yet accepted, places each queued run on the best
 *          machine that can take it now, and forwards the cancellations. A run no machine could ever take is
 *          UNSATISFIABLE; one that waits for room is NO_CAPACITY. The view is updated as runs are placed, so one
 *          round never sends more than the agents can take.
 */
void dispatchRound(peacock::RunStore& runs, Fleet& fleet, const Options& options) {
    refreshCapacity(fleet, options.capacityMilliseconds);
    const std::int64_t now = epochMilliseconds();

    // Exclusions live in the database, so they are read before taking the fleet lock.
    std::map<std::string, bool> excluded;
    for (const auto& member : fleet) {
        const auto flag = runs.agentExcluded(member->id);
        if (!flag) {
            std::fprintf(stderr, "dispatch: cannot read the exclusions: %s\n", flag.error().c_str());
            return;
        }
        excluded[member->id] = *flag;
    }
    std::vector<peacock::AgentCapacity> view;
    {
        std::lock_guard<std::mutex> lock(g_fleetMutex);
        for (const auto& member : fleet) {
            peacock::AgentCapacity capacity = member->capacity;
            capacity.agentId = member->id;
            capacity.usable = isReachable(*member, now, options.silenceMilliseconds) && !excluded[member->id];
            view.push_back(capacity);
        }
    }

    if (const auto pending = runs.unconfirmed()) {
        for (const peacock::AttemptRecord& attempt : *pending) {
            const auto run = runs.run(attempt.runId);
            if (!run || !run->has_value() || (*run)->cancelRequested) {
                continue;  // a cancellation settles this attempt in the last step
            }
            FleetMember* member = findMember(fleet, attempt.agentId);
            if (member == nullptr || excluded[attempt.agentId]) {
                continue;
            }
            (void)handleStartReply(runs, attempt,
                                   member->client->post("/runs/" + attempt.attemptId + "/start", (*run)->specJson));
        }
    }

    const auto queue = runs.queued();
    if (!queue) {
        std::fprintf(stderr, "dispatch: cannot read the queue: %s\n", queue.error().c_str());
        return;
    }
    for (const peacock::RunRecord& run : *queue) {
        peacock::Requirements requirements;
        requirements.os = run.requiredOs;
        requirements.tags = run.requiredTags;
        requirements.ramMb = run.ramMb;
        if (!peacock::satisfiable(view, requirements)) {
            (void)runs.setQueuedReason(run.runId, "UNSATISFIABLE");
            continue;
        }
        bool placed = false;
        for (const std::string& agentId : peacock::rankCandidates(view, requirements)) {
            FleetMember* member = findMember(fleet, agentId);
            if (member == nullptr) {
                continue;
            }
            const auto attempt = runs.beginAttempt(run.runId, agentId, epochMilliseconds());
            if (!attempt) {
                break;  // no longer queued: cancelled meanwhile
            }
            const Start outcome = handleStartReply(
                runs, *attempt, member->client->post("/runs/" + attempt->attemptId + "/start", run.specJson));
            if (outcome == Start::Refused) {
                noRoom(view, fleet, agentId);
                continue;  // this machine is full now: the next candidate gets the run
            }
            placed = true;
            if (outcome == Start::Accepted) {
                takeCapacity(view, agentId, run.ramMb);
            } else {
                // Unknown outcome: this agent gets nothing more this round; the attempt is resent later.
                noRoom(view, fleet, agentId);
            }
            break;
        }
        if (!placed) {
            (void)runs.setQueuedReason(run.runId, "NO_CAPACITY");
        }
    }

    if (const auto cancels = runs.attemptsToCancel()) {
        for (const peacock::AttemptRecord& attempt : *cancels) {
            FleetMember* member = findMember(fleet, attempt.agentId);
            if (member == nullptr || excluded[attempt.agentId]) {
                continue;
            }
            const auto reply = member->client->post("/runs/" + attempt.attemptId + "/cancel", "{}");
            if (!reply) {
                std::fprintf(stderr, "cancel %s: agent unreachable: %s\n", attempt.attemptId.c_str(),
                             reply.error().message.c_str());
            } else if (reply->status == 404) {
                (void)runs.closeAttempt(attempt.attemptId, "CANCELLED", peacock::run_state::kCancelled, "");
            }
        }
    }
}

/**
 * @brief Splits HOST:PORT at the last colon.
 */
bool splitHostPort(const std::string& text, std::string& host, int& port) {
    const auto colon = text.rfind(':');
    if (colon == std::string::npos || colon == 0 || colon + 1 >= text.size()) {
        return false;
    }
    char* end = nullptr;
    const long number = std::strtol(text.c_str() + colon + 1, &end, 10);
    if (*end != '\0' || number < 1 || number > 65535) {
        return false;
    }
    host = text.substr(0, colon);
    port = static_cast<int>(number);
    return true;
}

/**
 * @brief A run and its attempts, as JSON.
 */
std::string runJson(const peacock::RunRecord& run, const std::vector<peacock::AttemptRecord>& attempts) {
    std::string out = R"({"runId":)" + jsonQuote(run.runId) + R"(,"state":)" + jsonQuote(run.state) +
                      R"(,"reason":)" + jsonQuote(run.reason) + R"(,"cancelRequested":)" +
                      (run.cancelRequested ? "true" : "false") + R"(,"attempts":[)";
    for (std::size_t i = 0; i < attempts.size(); ++i) {
        const peacock::AttemptRecord& a = attempts[i];
        if (i > 0) {
            out += ',';
        }
        out += R"({"attemptId":)" + jsonQuote(a.attemptId) + R"(,"agentId":)" + jsonQuote(a.agentId) +
               R"(,"number":)" + std::to_string(a.number) + R"(,"state":)" + jsonQuote(a.state) +
               R"(,"confirmed":)" + (a.confirmed ? "true" : "false") + "}";
    }
    return out + "]}";
}

int main(int argc, char** argv) {
    Options options;
    if (!parseArgs(argc, argv, options)) {
        std::fprintf(stderr,
                     "usage: %s [port] --cert CERT.pem --key KEY.pem --client-ca CA.pem --admin-token-file FILE "
                     "[--journal-dir DIR] [--db FILE] [--revocation kid|jti] [--runs-db FILE] [--templates-dir DIR] "
                     "[--agent HOST:PORT --agent-id ID --agent-ca CA.pem --agent-cert CERT.pem --agent-key KEY.pem] "
                     "[--dispatch-ms N] [--max-start-failures N] [--drop-replies N]\n",
                     argv[0]);
        return 2;
    }

    httplib::SSLServer server(options.certPath.c_str(), options.keyPath.c_str(), options.clientCaPath.c_str());
    if (!server.is_valid()) {
        std::fprintf(stderr, "cannot load certificate %s, key %s or client CA %s\n", options.certPath.c_str(),
                     options.keyPath.c_str(), options.clientCaPath.c_str());
        return 2;
    }
    server.set_socket_options([](auto sock) {
        httplib::set_socket_opt(sock, SOL_SOCKET, SO_REUSEADDR, 1);
    });

    std::error_code ec;
    std::filesystem::create_directories(options.journalDir, ec);
    if (ec) {
        std::fprintf(stderr, "cannot create journal directory %s: %s\n", options.journalDir.c_str(),
                     ec.message().c_str());
        return 1;
    }
    const auto epoch = loadOrCreateEpoch(options.journalDir);
    if (!epoch) {
        std::fprintf(stderr, "%s\n", epoch.error().c_str());
        return 1;
    }

    const auto mode = peacock::parseRevocationMode(options.revocation);
    if (!mode) {
        std::fprintf(stderr, "%s\n", mode.error().c_str());
        return 2;
    }
    const auto adminSecret = readSecret(options.adminTokenPath);
    if (!adminSecret) {
        std::fprintf(stderr, "%s\n", adminSecret.error().c_str());
        return 2;
    }
    const auto trust = peacock::Trust::open(options.dbPath, *mode, std::chrono::system_clock::now());
    if (!trust) {
        std::fprintf(stderr, "%s\n", trust.error().c_str());
        return 1;
    }
    const auto runsOpened = peacock::RunStore::open(options.runsDbPath);
    if (!runsOpened) {
        std::fprintf(stderr, "%s\n", runsOpened.error().c_str());
        return 1;
    }
    peacock::RunStore& runs = **runsOpened;
    Fleet fleet;
    for (const auto& [id, address] : options.agents) {
        std::string host;
        int port = 0;
        if (!splitHostPort(address, host, port)) {
            std::fprintf(stderr, "--agent %s=%s: the address must be HOST:PORT\n", id.c_str(), address.c_str());
            return 2;
        }
        for (const auto& existing : fleet) {
            if (existing->id == id) {
                std::fprintf(stderr, "--agent %s is given twice\n", id.c_str());
                return 2;
            }
        }
        peacock::AgentEndpoint endpoint;
        endpoint.host = host;
        endpoint.port = port;
        endpoint.caPath = options.agentCaPath;
        endpoint.certPath = options.agentCertPath;
        endpoint.keyPath = options.agentKeyPath;
        auto member = std::make_unique<FleetMember>();
        member->id = id;
        member->client = std::make_unique<peacock::AgentClient>(endpoint);
        fleet.push_back(std::move(member));
    }

    Journals journals{options.journalDir};
    std::atomic<long> dropRemaining{options.dropReplies};

    server.Get("/health", [](const httplib::Request&, httplib::Response& res) {
        res.set_content(R"({"state":"UP"})", "application/json");
    });

    server.Post("/enroll", [&](const httplib::Request& req, httplib::Response& res) {
        const auto fields = stringMembers(req.body, {"agentId", "publicKeyPem", "proof"});
        if (!fields) {
            sendError(res, 400, fields.error());
            return;
        }
        if (!peacock::isValidAgentId(fields->at("agentId"))) {
            sendError(res, 400, "agentId must be 1 to 64 characters from [A-Za-z0-9_-]");
            return;
        }
        const auto answer = (*trust)->enroll(fields->at("agentId"), fields->at("publicKeyPem"), fields->at("proof"),
                                             std::chrono::system_clock::now());
        if (answer.refusal) {
            int status = 400;
            if (*answer.refusal == peacock::EnrollRefusal::NotAllowed) status = 403;
            if (*answer.refusal == peacock::EnrollRefusal::Revoked || *answer.refusal == peacock::EnrollRefusal::Conflict) {
                status = 409;
            }
            sendError(res, status, answer.message);
            return;
        }
        const bool created = *answer.outcome == peacock::EnrollOutcome::Created;
        res.status = created ? 201 : 200;
        res.set_content(created ? R"({"status":"enrolled"})" : R"({"status":"already enrolled"})", "application/json");
    });

    server.Post("/allow", [&](const httplib::Request& req, httplib::Response& res) {
        if (!sameSecret(bearerToken(req), *adminSecret)) {
            sendError(res, 401, "operator token required");
            return;
        }
        const auto fields = stringMembers(req.body, {"agentId"});
        if (!fields) {
            sendError(res, 400, fields.error());
            return;
        }
        if (auto allowed = (*trust)->allow(fields->at("agentId")); !allowed) {
            sendError(res, 400, allowed.error());
            return;
        }
        res.set_content(R"({"status":"allowed"})", "application/json");
    });

    server.Post("/revoke", [&](const httplib::Request& req, httplib::Response& res) {
        if (!sameSecret(bearerToken(req), *adminSecret)) {
            sendError(res, 401, "operator token required");
            return;
        }
        std::expected<void, std::string> done;
        if (*mode == peacock::RevocationMode::Kid) {
            const auto fields = stringMembers(req.body, {"agentId"});
            if (!fields) {
                sendError(res, 400, fields.error());
                return;
            }
            done = (*trust)->revokeAgent(fields->at("agentId"));
            if (done) {
                const auto marked = runs.revokeAgent(fields->at("agentId"));
                if (!marked) {
                    sendError(res, 500, "agent revoked, but its runs were not updated: " + marked.error());
                    return;
                }
            }
        } else {
            const auto root = TK4CPP::JSON::parse(req.body);
            if (!root || !root->asObject()) {
                sendError(res, 400, "body must be a JSON object");
                return;
            }
            const auto object = root->asObject();
            const TK4CPP::JSON::Value* jti = member(object->get(), "jti");
            const TK4CPP::JSON::Value* expires = member(object->get(), "expiresAt");
            if (jti == nullptr || expires == nullptr) {
                sendError(res, 400, "jti and expiresAt are required in jti mode");
                return;
            }
            const auto jtiText = jti->asString();
            const auto expiresSeconds = expires->asInt64();
            if (!jtiText || !expiresSeconds) {
                sendError(res, 400, "jti must be a string and expiresAt an integer (seconds since the epoch)");
                return;
            }
            done = (*trust)->revokeToken(*jtiText,
                                         std::chrono::system_clock::time_point{std::chrono::seconds{*expiresSeconds}});
        }
        if (!done) {
            sendError(res, 400, done.error());
            return;
        }
        res.set_content(R"({"status":"revoked"})", "application/json");
    });

    server.Post("/events", [&](const httplib::Request& req, httplib::Response& res) {
        const auto request = parseRequest(req.body);
        if (!request) {
            sendError(res, 400, request.error());
            return;
        }
        const auto claims = (*trust)->authenticate(bearerToken(req), request->agentId, std::chrono::system_clock::now());
        if (!claims) {
            std::fprintf(stderr, "refused agent=%s: %s\n", request->agentId.c_str(), claims.error().c_str());
            sendError(res, 401, claims.error());
            return;
        }
        if (*mode == peacock::RevocationMode::Jti) {
            std::fprintf(stderr, "accepted agent=%s jti=%s expires=%lld\n", request->agentId.c_str(),
                         claims->tokenId.c_str(),
                         static_cast<long long>(std::chrono::duration_cast<std::chrono::seconds>(
                                                    claims->expiresAt.time_since_epoch()).count()));
        }
        if (auto applied = applyEventStates(runs, *request, options.maxStartFailures); !applied) {
            sendError(res, 500, "cannot apply the states of the agent: " + applied.error());
            return;
        }
        const auto stored = journals.store(*request);
        if (!stored) {
            sendError(res, 500, stored.error());
            return;
        }
        // Test hook: the request is stored, but the agent does not learn it.
        if (dropRemaining.fetch_sub(1) > 0) {
            sendError(res, 503, "reply withheld by --drop-replies");
            return;
        }
        res.set_content(R"({"ackedSeq":)" + std::to_string(stored->watermark) + R"(,"gap":)" +
                            (stored->gap ? "true" : "false") + R"(,"epoch":)" + jsonQuote(*epoch) +
                            R"(,"stream":)" + jsonQuote(stored->stream) + "}",
                        "application/json");
    });

    server.Post("/runs", [&](const httplib::Request& req, httplib::Response& res) {
        if (!sameSecret(bearerToken(req), *adminSecret)) {
            sendError(res, 401, "operator token required");
            return;
        }
        const std::string submissionId = req.get_header_value("X-Submission-Id");
        if (!peacock::isValidAgentId(submissionId)) {
            sendError(res, 400, "header X-Submission-Id is required: 1 to 64 characters from [A-Za-z0-9_-]");
            return;
        }
        const auto job = peacock::parseJobRequest(req.body, options.templatesDir);
        if (!job) {
            sendError(res, 400, job.error().message);
            return;
        }
        const auto submitted = runs.submit(submissionId, *job, epochMilliseconds());
        if (!submitted) {
            sendError(res, 500, submitted.error());
            return;
        }
        if (submitted->conflict) {
            sendError(res, 409, "submission id was already used for a different job");
            return;
        }
        const auto run = runs.run(submitted->runId);
        if (!run || !run->has_value()) {
            sendError(res, 500, "submitted run cannot be read back");
            return;
        }
        res.status = submitted->created ? 202 : 200;
        res.set_content(R"({"runId":)" + jsonQuote(submitted->runId) + R"(,"state":)" + jsonQuote((*run)->state) + "}",
                        "application/json");
    });

    server.Get(R"(/runs/([^/]+))", [&](const httplib::Request& req, httplib::Response& res) {
        if (!sameSecret(bearerToken(req), *adminSecret)) {
            sendError(res, 401, "operator token required");
            return;
        }
        const std::string runId = req.matches[1];
        const auto run = runs.run(runId);
        if (!run) {
            sendError(res, 500, run.error());
            return;
        }
        if (!run->has_value()) {
            sendError(res, 404, "unknown runId");
            return;
        }
        const auto attempts = runs.attempts(runId);
        if (!attempts) {
            sendError(res, 500, attempts.error());
            return;
        }
        res.set_content(runJson(**run, *attempts), "application/json");
    });

    server.Post(R"(/runs/([^/]+)/cancel)", [&](const httplib::Request& req, httplib::Response& res) {
        if (!sameSecret(bearerToken(req), *adminSecret)) {
            sendError(res, 401, "operator token required");
            return;
        }
        const std::string runId = req.matches[1];
        const auto run = runs.run(runId);
        if (!run) {
            sendError(res, 500, run.error());
            return;
        }
        if (!run->has_value()) {
            sendError(res, 404, "unknown runId");
            return;
        }
        const auto state = runs.requestCancel(runId);
        if (!state) {
            sendError(res, 409, state.error());
            return;
        }
        res.status = *state == peacock::run_state::kCancelled ? 200 : 202;
        res.set_content(R"({"runId":)" + jsonQuote(runId) + R"(,"state":)" + jsonQuote(*state) + "}",
                        "application/json");
    });

    server.Get("/agents", [&](const httplib::Request& req, httplib::Response& res) {
        if (!sameSecret(bearerToken(req), *adminSecret)) {
            sendError(res, 401, "operator token required");
            return;
        }
        const std::int64_t now = epochMilliseconds();
        struct Row {
            std::string id;
            peacock::AgentCapacity capacity;
            std::int64_t lastSeenMs = 0;
            bool reachable = false;
        };
        std::vector<Row> rows;
        {
            std::lock_guard<std::mutex> lock(g_fleetMutex);
            for (const auto& member : fleet) {
                rows.push_back(Row{member->id, member->capacity, member->lastSeenMs,
                                   isReachable(*member, now, options.silenceMilliseconds)});
            }
        }
        std::string out = "[";
        for (std::size_t i = 0; i < rows.size(); ++i) {
            const Row& row = rows[i];
            // Revoked and declared-dead agents are permanent states; UNREACHABLE is the only one that heals.
            const bool revoked = runs.agentRevoked(row.id).value_or(false);
            const bool excluded = runs.agentExcluded(row.id).value_or(false);
            const char* state = revoked ? "REVOKED" : excluded ? "DECLARED_DEAD" : row.reachable ? "ONLINE" : "UNREACHABLE";
            std::string tags = "[";
            for (std::size_t t = 0; t < row.capacity.tags.size(); ++t) {
                if (t > 0) {
                    tags += ",";
                }
                tags += jsonQuote(row.capacity.tags[t]);
            }
            tags += "]";
            if (i > 0) {
                out += ",";
            }
            out += std::format(
                R"({{"agentId":{},"state":"{}","lastSeenMs":{},"os":{},"cpuLoad":{:.2f},"ramTotalMb":{},"ramFreeMb":{},"slotsFree":{},"tags":{}}})",
                jsonQuote(row.id), state, row.lastSeenMs, jsonQuote(row.capacity.os), row.capacity.cpuLoad,
                row.capacity.ramTotalMb, row.capacity.ramFreeMb, row.capacity.slotsFree, tags);
        }
        out += "]";
        res.set_content(out, "application/json");
    });

    server.Post(R"(/agents/([^/]+)/declare-dead)", [&](const httplib::Request& req, httplib::Response& res) {
        if (!sameSecret(bearerToken(req), *adminSecret)) {
            sendError(res, 401, "operator token required");
            return;
        }
        const std::string id = req.matches[1];
        const std::string actor = req.get_header_value("X-Operator");
        if (!peacock::isValidAgentId(actor)) {
            sendError(res, 400, "header X-Operator is required: who declares the agent dead");
            return;
        }
        const auto fields = stringMembers(req.body, {"reason"});
        if (!fields || fields->at("reason").empty()) {
            sendError(res, 400, "body needs a non-empty reason");
            return;
        }
        std::int64_t lastSeen = 0;
        bool known = false;
        {
            std::lock_guard<std::mutex> lock(g_fleetMutex);
            if (FleetMember* member = findMember(fleet, id); member != nullptr) {
                known = true;
                lastSeen = member->lastSeenMs;
            }
        }
        if (!known) {
            sendError(res, 404, "unknown agent");
            return;
        }
        const std::int64_t now = epochMilliseconds();
        if (lastSeen > 0 && now - lastSeen <= options.silenceMilliseconds) {
            sendError(res, 409, "the agent is still reachable: it can be declared dead only when UNREACHABLE");
            return;
        }
        const auto settled = runs.declareAgentDead(id, actor, fields->at("reason"), now, options.maxAttempts);
        if (!settled) {
            sendError(res, 500, settled.error());
            return;
        }
        res.set_content(R"({"agentId":)" + jsonQuote(id) + R"(,"state":"DECLARED_DEAD","settledRuns":)" +
                            std::to_string(*settled) + "}",
                        "application/json");
    });

    if (!server.bind_to_port(kHost, options.port)) {
        std::fprintf(stderr, "cannot bind %s:%d\n", kHost, options.port);
        return 1;
    }
    std::signal(SIGINT, onShutdownSignal);
    std::signal(SIGTERM, onShutdownSignal);
    std::printf("peacock_central listening on https://%s:%d\n", kHost, options.port);
    std::fflush(stdout);

    std::thread serving([&server] { server.listen_after_bind(); });
    // Dispatch loop: sends queued runs to the agent, once per interval, until shutdown.
    std::thread dispatcher([&runs, &fleet, &options] {
        while (g_shutdownRequested == 0) {
            for (long waited = 0; waited < options.dispatchMilliseconds && g_shutdownRequested == 0; waited += 50) {
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
            }
            if (g_shutdownRequested == 0) {
                dispatchRound(runs, fleet, options);
            }
        }
    });
    while (g_shutdownRequested == 0) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    server.stop();
    serving.join();
    dispatcher.join();
    return 0;
}
