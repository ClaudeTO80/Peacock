/**
 * @file EventSender.cpp
 * @brief Implementation of the agent's event delivery loop.
 */
#include "EventSender.hpp"

#include "Peacock/AtomicFile.hpp"

#include <TK4CPP/JSON/Json.h>
#include <TK4CPP/JSON/Value.h>

#include <algorithm>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <random>
#include <thread>
#include <utility>

namespace peacock {

namespace {

/// First delay after a failed delivery.
constexpr std::chrono::milliseconds kBackoffFirst{1000};

/// Longest delay between two attempts while the dispatcher stays unreachable.
constexpr std::chrono::milliseconds kBackoffMax{30000};

/**
 * @brief Escapes a text for a JSON string literal.
 */
std::string quote(std::string_view text) {
    std::string out = "\"";
    for (const char c : text) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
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
    out.push_back('"');
    return out;
}

/**
 * @brief Next delay after a failure: doubled, capped, and spread by up to 20 % so that agents do not retry
 *        in step.
 */
std::chrono::milliseconds nextBackoff(std::chrono::milliseconds previous) {
    static thread_local std::mt19937 generator{std::random_device{}()};
    const auto doubled = previous.count() == 0 ? kBackoffFirst : std::min(previous * 2, kBackoffMax);
    std::uniform_int_distribution<long long> jitter(-doubled.count() / 5, doubled.count() / 5);
    return std::min(doubled + std::chrono::milliseconds(jitter(generator)), kBackoffMax);
}

}  // namespace

std::string eventPayload(std::string_view attemptId, std::string_view state, std::int64_t atMs) {
    return R"({"attemptId":)" + quote(attemptId) + R"(,"state":)" + quote(state) + R"(,"atMs":)" +
           std::to_string(atMs) + "}";
}

EventSender::EventSender(EventLog& log, std::mutex& logMutex, CentralSettings settings, SnapshotProvider snapshot)
    : log_(log), logMutex_(logMutex), settings_(std::move(settings)), snapshot_(std::move(snapshot)) {
    std::error_code ec;
    if (std::filesystem::exists(settings_.epochFile, ec)) {
        std::ifstream in(settings_.epochFile, std::ios::binary);
        knownEpoch_.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    }
}

void EventSender::pause(std::chrono::milliseconds duration, const std::atomic<bool>& stop) {
    for (auto waited = std::chrono::milliseconds(0); waited < duration && !stop.load();
         waited += std::chrono::milliseconds(50)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
}

std::expected<EventSender::Reply, std::string> EventSender::post(const std::string& body) const {
    const AgentClient client(settings_.endpoint);
    std::vector<std::pair<std::string, std::string>> headers;
    if (settings_.token) {
        auto token = settings_.token();
        if (!token) {
            return std::unexpected(token.error());
        }
        headers.emplace_back("Authorization", "Bearer " + *token);
    }
    const auto answer = client.post("/events", body, headers);
    if (!answer) {
        return std::unexpected(answer.error().message);
    }
    if (answer->status != 200) {
        return std::unexpected("dispatcher answered " + std::to_string(answer->status));
    }
    const auto root = TK4CPP::JSON::parse(answer->body);
    if (!root) {
        return std::unexpected("dispatcher answer is not JSON");
    }
    const auto object = root->asObject();
    if (!object) {
        return std::unexpected("dispatcher answer is not a JSON object");
    }
    const auto& members = object->get();
    const auto acked = members.find("ackedSeq");
    const auto epoch = members.find("epoch");
    const auto stream = members.find("stream");
    if (acked == members.end() || epoch == members.end() || stream == members.end()) {
        return std::unexpected("dispatcher answer lacks ackedSeq, epoch or stream");
    }
    const auto ackedValue = acked->second.asInt64();
    const auto epochValue = epoch->second.asString();
    const auto streamValue = stream->second.asString();
    if (!ackedValue || *ackedValue < 0 || !epochValue || epochValue->empty() || !streamValue) {
        return std::unexpected("dispatcher answer has a bad ackedSeq, epoch or stream");
    }
    return Reply{static_cast<std::uint64_t>(*ackedValue), *epochValue, *streamValue};
}

void EventSender::acknowledge(std::uint64_t seq) {
    std::lock_guard<std::mutex> lock(logMutex_);
    if (const auto done = log_.ack(seq); !done) {
        std::fprintf(stderr, "event sender: cannot acknowledge %llu: %s\n",
                     static_cast<unsigned long long>(seq), done.error().message.c_str());
        std::fflush(stderr);
    }
}

void EventSender::rememberEpoch(const std::string& epoch) {
    knownEpoch_ = epoch;
    if (auto written = writeFileAtomic(settings_.epochFile, epoch); !written) {
        // Without the file the next start cannot tell this stream is known; it then resynchronises, which is safe.
        std::fprintf(stderr, "event sender: cannot remember dispatcher epoch: %s\n", written.error().c_str());
        std::fflush(stderr);
    }
}

std::expected<void, std::string> EventSender::resynchronise() {
    const auto snapshot = snapshot_();
    if (!snapshot) {
        return std::unexpected("cannot take snapshot: " + snapshot.error());
    }
    const std::string body = R"({"agentId":)" + quote(settings_.agentId) + R"(,"stream":)" +
                             quote(settings_.streamId) + R"(,"snapshot":{"baseSeq":)" +
                             std::to_string(snapshot->baseSeq) + R"(,"states":)" + snapshot->statesJson + "}}";
    const auto reply = post(body);
    if (!reply) {
        return std::unexpected(reply.error());
    }
    if (reply->stream != settings_.streamId) {
        return std::unexpected("dispatcher did not take the snapshot of this stream");
    }
    if (reply->ackedSeq != snapshot->baseSeq) {
        return std::unexpected("dispatcher stored base " + std::to_string(reply->ackedSeq) + " instead of " +
                               std::to_string(snapshot->baseSeq));
    }
    rememberEpoch(reply->epoch);
    acknowledge(snapshot->baseSeq);
    return {};
}

void EventSender::run(const std::atomic<bool>& stop) {
    std::chrono::milliseconds backoff{0};
    while (!stop.load()) {
        std::vector<EventRecord> batch;
        std::uint64_t ackedBefore = 0;
        {
            std::lock_guard<std::mutex> lock(logMutex_);
            const auto& pending = log_.pending();
            const std::size_t count = std::min(pending.size(), settings_.batchSize);
            batch.assign(pending.begin(), pending.begin() + static_cast<std::ptrdiff_t>(count));
            ackedBefore = log_.ackedSeq();
        }
        if (batch.empty()) {
            pause(settings_.idleInterval, stop);
            continue;
        }

        // The batch is embedded as it is: each payload is a JSON object written by eventPayload().
        std::string body = R"({"agentId":)" + quote(settings_.agentId) + R"(,"stream":)" +
                           quote(settings_.streamId) + R"(,"events":[)";
        for (std::size_t i = 0; i < batch.size(); ++i) {
            if (i > 0) {
                body += ',';
            }
            body += R"({"seq":)" + std::to_string(batch[i].seq) + R"(,"event":)" + batch[i].payload + "}";
        }
        body += "]}";

        const auto reply = post(body);
        const auto fail = [&](const std::string& reason) {
            std::fprintf(stderr, "event sender: delivery to dispatcher failed (%s); retrying\n", reason.c_str());
            std::fflush(stderr);
            backoff = nextBackoff(backoff);
            pause(backoff, stop);
        };
        if (!reply) {
            fail(reply.error());
            continue;
        }

        // The dispatcher does not hold this agent's current stream, or its database is not the one this agent
        // synchronised with. Either way the log cannot be replayed: a snapshot takes over. A fresh agent with
        // nothing acknowledged yet simply starts its stream.
        const bool unknownStream = reply->stream != settings_.streamId ||
                                   (knownEpoch_.empty() ? ackedBefore > 0 : reply->epoch != knownEpoch_);
        if (unknownStream) {
            std::fprintf(stderr, "event sender: dispatcher does not hold this agent's current events; sending a snapshot\n");
            std::fflush(stderr);
            if (const auto synced = resynchronise(); !synced) {
                fail(synced.error());
                continue;
            }
            backoff = std::chrono::milliseconds(0);
            continue;
        }
        if (knownEpoch_.empty()) {
            rememberEpoch(reply->epoch);
        }

        // An acknowledgement that does not move forward is a failure: resending at once would spin.
        if (reply->ackedSeq <= ackedBefore) {
            fail("no progress, acknowledged " + std::to_string(reply->ackedSeq));
            continue;
        }
        backoff = std::chrono::milliseconds(0);
        acknowledge(reply->ackedSeq);
    }
}

}  // namespace peacock
