/**
 * @file main.cpp
 * @brief Receiving end of the agent event stream: stores each agent's events once and acknowledges them.
 *
 * Serves `POST /events` and `GET /health` over mutual TLS. The request carries the agent identifier and
 * a list of `{"seq": N, "event": {...}}` items in sequence order. Each item is stored in the journal of
 * that agent (see EventJournal): a repeated item is ignored, and an item that skips a sequence number
 * stops the batch. The answer is `{"ackedSeq": W, "gap": false}`, where W is the highest sequence number
 * stored for the agent, so the agent knows what it may drop from its log.
 *
 * Usage: `peacock_central PORT --cert CERT.pem --key KEY.pem --client-ca CA.pem [--journal-dir DIR]
 *         [--drop-replies N]`
 *
 * `--drop-replies N` is a test hook: the first N batches are stored, but their answer is replaced by
 * `503`, which makes the agent send them again. Without it the flag is not used.
 *
 * Exit status: 0 on normal shutdown, 2 on invalid arguments or unusable TLS files, 1 if the port cannot be
 * bound or the journal directory cannot be created.
 */
#include <httplib.h>

#include "Peacock/EventJournal.hpp"

#include <TK4CPP/JSON/Json.h>
#include <TK4CPP/JSON/Value.h>

#include <atomic>
#include <chrono>
#include <expected>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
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
    int port = kDefaultPort;                 ///< TCP port on 127.0.0.1.
    std::string certPath;                    ///< PEM certificate; required.
    std::string keyPath;                     ///< PEM private key; required.
    std::string clientCaPath;                ///< PEM CA that signs the agents' certificates; required.
    std::string journalDir = "peacock-journal";  ///< One journal file per agent.
    long dropReplies = 0;                    ///< Test hook: answers to withhold after storing.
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
            arg == "--drop-replies") {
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
    return !out.certPath.empty() && !out.keyPath.empty() && !out.clientCaPath.empty();
}

/**
 * @brief One batch item, decoded from the request.
 */
struct Item {
    std::uint64_t seq = 0;   ///< Sequence number assigned by the agent.
    std::string payload;     ///< Event object as one line of JSON.
};

/**
 * @brief Decodes `{"agentId": ..., "events": [{"seq": N, "event": {...}}, ...]}`.
 * @return The agent identifier and the items, or a message describing the first problem.
 */
std::expected<std::pair<std::string, std::vector<Item>>, std::string> parseBatch(const std::string& body) {
    const auto root = TK4CPP::JSON::parse(body);
    if (!root) {
        return std::unexpected("body is not valid JSON");
    }
    const auto object = root->asObject();
    if (!object) {
        return std::unexpected("body must be a JSON object");
    }
    const auto& members = object->get();

    const auto agent = members.find("agentId");
    if (agent == members.end()) {
        return std::unexpected("agentId is missing");
    }
    const auto agentId = agent->second.asString();
    if (!agentId || !peacock::isValidAgentId(*agentId)) {
        return std::unexpected("agentId must be 1 to 64 characters from [A-Za-z0-9_-]");
    }

    const auto events = members.find("events");
    if (events == members.end()) {
        return std::unexpected("events is missing");
    }
    const auto array = events->second.asArray();
    if (!array) {
        return std::unexpected("events must be an array");
    }

    std::vector<Item> items;
    for (const TK4CPP::JSON::Value& element : array->get()) {
        const auto entry = element.asObject();
        if (!entry) {
            return std::unexpected("each event must be an object");
        }
        const auto seqIt = entry->get().find("seq");
        const auto eventIt = entry->get().find("event");
        if (seqIt == entry->get().end() || eventIt == entry->get().end()) {
            return std::unexpected("each event needs seq and event");
        }
        const auto seq = seqIt->second.asInt64();
        if (!seq || *seq < 1) {
            return std::unexpected("seq must be a positive integer");
        }
        if (!eventIt->second.isObject()) {
            return std::unexpected("event must be an object");
        }
        items.push_back(Item{static_cast<std::uint64_t>(*seq), TK4CPP::JSON::serialize(eventIt->second)});
    }
    return std::make_pair(*agentId, std::move(items));
}

/**
 * @brief Journals of all agents, opened on first use.
 */
class Journals {
public:
    explicit Journals(std::filesystem::path dir) : dir_(std::move(dir)) {}

    /**
     * @brief Stores a batch for one agent, stopping at the first gap.
     * @return The stored watermark and whether a gap stopped the batch, or an error message.
     */
    std::expected<std::pair<std::uint64_t, bool>, std::string> store(const std::string& agentId,
                                                                    const std::vector<Item>& items) {
        std::lock_guard<std::mutex> lock(mutex_);
        auto found = journals_.find(agentId);
        if (found == journals_.end()) {
            auto opened = peacock::EventJournal::open(dir_ / (agentId + ".journal"));
            if (!opened) {
                return std::unexpected("cannot open journal: " + opened.error().message);
            }
            found = journals_.emplace(agentId, std::move(*opened)).first;
        }
        peacock::EventJournal& journal = found->second;
        for (const Item& item : items) {
            const auto outcome = journal.accept(item.seq, item.payload);
            if (!outcome) {
                return std::unexpected("cannot store event: " + outcome.error().message);
            }
            if (*outcome == peacock::JournalOutcome::Gap) {
                return std::make_pair(journal.watermark(), true);
            }
        }
        return std::make_pair(journal.watermark(), false);
    }

private:
    std::filesystem::path dir_;
    std::mutex mutex_;
    std::map<std::string, peacock::EventJournal> journals_;
};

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

    Journals journals{options.journalDir};
    std::atomic<long> dropRemaining{options.dropReplies};

    server.Get("/health", [](const httplib::Request&, httplib::Response& res) {
        res.set_content(R"({"state":"UP"})", "application/json");
    });

    server.Post("/events", [&](const httplib::Request& req, httplib::Response& res) {
        const auto batch = parseBatch(req.body);
        if (!batch) {
            res.status = 400;
            res.set_content(R"({"error":)" + jsonQuote(batch.error()) + "}", "application/json");
            return;
        }
        const auto stored = journals.store(batch->first, batch->second);
        if (!stored) {
            res.status = 500;
            res.set_content(R"({"error":)" + jsonQuote(stored.error()) + "}", "application/json");
            return;
        }
        // Test hook: the events are stored, but the agent does not learn it.
        if (dropRemaining.fetch_sub(1) > 0) {
            res.status = 503;
            res.set_content(R"({"error":"reply withheld by --drop-replies"})", "application/json");
            return;
        }
        res.set_content(R"({"ackedSeq":)" + std::to_string(stored->first) + R"(,"gap":)" +
                            (stored->second ? "true" : "false") + "}",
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
