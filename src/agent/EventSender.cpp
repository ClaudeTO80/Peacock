/**
 * @file EventSender.cpp
 * @brief Implementation of the agent's event delivery loop.
 */
#include "EventSender.hpp"

#include <TK4CPP/JSON/Json.h>
#include <TK4CPP/JSON/Value.h>

#include <algorithm>
#include <cstdio>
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

EventSender::EventSender(EventLog& log, std::mutex& logMutex, CentralSettings settings)
    : log_(log), logMutex_(logMutex), settings_(std::move(settings)) {}

void EventSender::pause(std::chrono::milliseconds duration, const std::atomic<bool>& stop) {
    for (auto waited = std::chrono::milliseconds(0); waited < duration && !stop.load(); waited += std::chrono::milliseconds(50)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
}

std::expected<std::uint64_t, std::string> EventSender::sendBatch(const std::vector<EventRecord>& batch) const {
    // The payloads are JSON objects written by eventPayload(), so they are embedded as they are.
    std::string body = R"({"agentId":)" + quote(settings_.agentId) + R"(,"events":[)";
    for (std::size_t i = 0; i < batch.size(); ++i) {
        if (i > 0) {
            body += ',';
        }
        body += R"({"seq":)" + std::to_string(batch[i].seq) + R"(,"event":)" + batch[i].payload + "}";
    }
    body += "]}";

    const AgentClient client(settings_.endpoint);
    const auto reply = client.post("/events", body);
    if (!reply) {
        return std::unexpected(reply.error().message);
    }
    if (reply->status != 200) {
        return std::unexpected("dispatcher answered " + std::to_string(reply->status));
    }
    const auto root = TK4CPP::JSON::parse(reply->body);
    if (!root) {
        return std::unexpected("dispatcher answer is not JSON");
    }
    const auto object = root->asObject();
    if (!object) {
        return std::unexpected("dispatcher answer is not an object");
    }
    const auto it = object->get().find("ackedSeq");
    if (it == object->get().end()) {
        return std::unexpected("dispatcher answer has no ackedSeq");
    }
    const auto acked = it->second.asInt64();
    if (!acked || *acked < 0) {
        return std::unexpected("dispatcher answer has a bad ackedSeq");
    }
    return static_cast<std::uint64_t>(*acked);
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

        const auto acked = sendBatch(batch);
        // An acknowledgement that does not move forward is a failure: resending at once would spin.
        if (!acked || *acked <= ackedBefore) {
            const std::string reason = acked ? "no progress, acknowledged " + std::to_string(*acked)
                                             : acked.error();
            std::fprintf(stderr, "event sender: delivery to dispatcher failed (%s); retrying\n", reason.c_str());
            std::fflush(stderr);
            backoff = nextBackoff(backoff);
            pause(backoff, stop);
            continue;
        }
        backoff = std::chrono::milliseconds(0);

        std::lock_guard<std::mutex> lock(logMutex_);
        if (const auto done = log_.ack(*acked); !done) {
            std::fprintf(stderr, "event sender: cannot acknowledge %llu: %s\n",
                         static_cast<unsigned long long>(*acked), done.error().message.c_str());
            std::fflush(stderr);
        }
    }
}

}  // namespace peacock
