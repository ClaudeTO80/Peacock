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
#include "Peacock/EventJournal.hpp"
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
            arg == "--drop-replies" || arg == "--db" || arg == "--revocation" || arg == "--admin-token-file") {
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
            } else {
                char* end = nullptr;
                const long number = std::strtol(value.c_str(), &end, 10);
                if (end == value.c_str() || *end != '\0' || number < 0) {
                    return false;
                }
                out.dropReplies = number;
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
int main(int argc, char** argv) {
    Options options;
    if (!parseArgs(argc, argv, options)) {
        std::fprintf(stderr,
                     "usage: %s [port] --cert CERT.pem --key KEY.pem --client-ca CA.pem [--journal-dir DIR] "
                     "[--drop-replies N]\n",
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

    if (!server.bind_to_port(kHost, options.port)) {
        std::fprintf(stderr, "cannot bind %s:%d\n", kHost, options.port);
        return 1;
    }
    std::signal(SIGINT, onShutdownSignal);
    std::signal(SIGTERM, onShutdownSignal);
    std::printf("peacock_central listening on https://%s:%d\n", kHost, options.port);
    std::fflush(stdout);

    std::thread serving([&server] { server.listen_after_bind(); });
    while (g_shutdownRequested == 0) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    server.stop();
    serving.join();
    return 0;
}
