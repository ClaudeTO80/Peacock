/**
 * @file EventSender.hpp
 * @brief Sending side of the event stream: delivers the agent's logged events to the dispatcher.
 *
 * One thread reads the event log from the last acknowledged sequence number, posts the pending events in
 * order, and acknowledges what the dispatcher has stored. A failed delivery is retried with exponential
 * backoff and jitter, and the events stay in the log until they are acknowledged.
 *
 * Every answer of the dispatcher names its database (the epoch) and the stream it holds for this agent. If
 * the epoch is not the one this agent knows, the dispatcher has lost the stream; if the stream is not this
 * agent's, the agent's log is a new one (its file was lost). In both cases the agent sends a snapshot of the
 * current states instead of its log, and the snapshot acknowledges every event it covers.
 */
#ifndef PEACOCK_AGENT_EVENT_SENDER_HPP
#define PEACOCK_AGENT_EVENT_SENDER_HPP

#include "Peacock/AgentClient.hpp"
#include "Peacock/EventLog.hpp"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace peacock {

/**
 * @brief The states of every attempt, as seen when the snapshot was taken.
 */
struct Snapshot {
    std::uint64_t baseSeq = 0;  ///< Highest event sequence number reflected in the states.
    std::string statesJson;     ///< JSON array of `{"attemptId": ..., "state": ...}`.
};

/**
 * @brief Produces a consistent snapshot; called by the sender thread, which holds no lock.
 */
using SnapshotProvider = std::function<std::expected<Snapshot, std::string>()>;

/**
 * @brief Where the dispatcher listens and how this agent identifies itself to it.
 */
struct CentralSettings {
    AgentEndpoint endpoint;                       ///< Dispatcher address and certificates.
    std::string agentId;                          ///< Identifier of this agent in the dispatcher.
    std::string streamId;                         ///< Identifier of this agent's event stream; new when the log is new.
    std::filesystem::path epochFile;              ///< Where the epoch of the dispatcher's database is kept.
    std::size_t batchSize = 100;                  ///< Maximum events per request.
    std::chrono::milliseconds idleInterval{500};  ///< Wait between checks when nothing is pending.
    /// Produces the token sent with each request (`Authorization: Bearer`). Empty: no token is sent.
    std::function<std::expected<std::string, std::string>()> token;
};

/**
 * @brief Builds the JSON body of one event: the attempt, the state it moved to and the time of the change.
 * @param attemptId Attempt whose state changed.
 * @param state New state.
 * @param atMs Milliseconds since the Unix epoch.
 * @return One-line JSON object.
 */
std::string eventPayload(std::string_view attemptId, std::string_view state, std::int64_t atMs);

/**
 * @brief Delivers logged events to the dispatcher until asked to stop.
 * @note The log is shared with the threads that append events: every access goes through @p logMutex.
 */
class EventSender {
public:
    /**
     * @brief Builds a sender for @p log. The epoch known from an earlier run is read from settings.epochFile.
     * @param log Event log to deliver; must outlive the sender.
     * @param logMutex Mutex that guards @p log.
     * @param settings Dispatcher and identity.
     * @param snapshot Produces the snapshot used when the dispatcher has lost the stream.
     */
    EventSender(EventLog& log, std::mutex& logMutex, CentralSettings settings, SnapshotProvider snapshot);

    /**
     * @brief Delivers events until @p stop becomes true.
     * @param stop Set by the main thread to end the loop; checked at least every 50 ms.
     */
    void run(const std::atomic<bool>& stop);

private:
    /// Fields of a dispatcher answer.
    struct Reply {
        std::uint64_t ackedSeq = 0;  ///< Highest sequence number the dispatcher has stored.
        std::string epoch;           ///< Identifier of the dispatcher's database.
        std::string stream;          ///< Stream the dispatcher holds for this agent.
    };

    /**
     * @brief Posts a JSON body to `/events` and parses the answer.
     */
    std::expected<Reply, std::string> post(const std::string& body) const;

    /**
     * @brief Sends the snapshot and acknowledges the events it covers.
     */
    std::expected<void, std::string> resynchronise();

    /**
     * @brief Acknowledges events up to @p seq under the log mutex, reporting a failure on stderr.
     */
    void acknowledge(std::uint64_t seq);

    /**
     * @brief Remembers the dispatcher's epoch in memory and on disk.
     */
    void rememberEpoch(const std::string& epoch);

    /**
     * @brief Sleeps for @p duration, returning early when @p stop is set.
     */
    static void pause(std::chrono::milliseconds duration, const std::atomic<bool>& stop);

    EventLog& log_;
    std::mutex& logMutex_;
    CentralSettings settings_;
    SnapshotProvider snapshot_;
    std::string knownEpoch_;  ///< Epoch of the dispatcher's database this agent last synchronised with.
};

}  // namespace peacock

#endif  // PEACOCK_AGENT_EVENT_SENDER_HPP
