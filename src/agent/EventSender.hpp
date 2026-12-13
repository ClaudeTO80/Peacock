/**
 * @file EventSender.hpp
 * @brief Sending side of the event stream: delivers the agent's logged events to the dispatcher.
 *
 * One thread reads the event log from the last acknowledged sequence number, posts the pending events in
 * order, and acknowledges what the dispatcher has stored. A failed delivery is retried with exponential
 * backoff and jitter, and the events stay in the log until they are acknowledged.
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
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace peacock {

/**
 * @brief Where the dispatcher listens and how this agent identifies itself to it.
 */
struct CentralSettings {
    AgentEndpoint endpoint;                                   ///< Dispatcher address and certificates.
    std::string agentId;                                      ///< Identifier of this agent in the dispatcher.
    std::size_t batchSize = 100;                              ///< Maximum events per request.
    std::chrono::milliseconds idleInterval{500};              ///< Wait between checks when nothing is pending.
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
     * @brief Builds a sender for @p log.
     * @param log Event log to deliver; must outlive the sender.
     * @param logMutex Mutex that guards @p log.
     * @param settings Dispatcher and identity.
     */
    EventSender(EventLog& log, std::mutex& logMutex, CentralSettings settings);

    /**
     * @brief Delivers events until @p stop becomes true.
     * @param stop Set by the main thread to end the loop; checked at least every 50 ms.
     */
    void run(const std::atomic<bool>& stop);

private:
    /**
     * @brief Posts one batch and returns the sequence number the dispatcher has stored up to.
     */
    std::expected<std::uint64_t, std::string> sendBatch(const std::vector<EventRecord>& batch) const;

    /**
     * @brief Sleeps for @p duration, returning early when @p stop is set.
     */
    static void pause(std::chrono::milliseconds duration, const std::atomic<bool>& stop);

    EventLog& log_;
    std::mutex& logMutex_;
    CentralSettings settings_;
};

}  // namespace peacock

#endif  // PEACOCK_AGENT_EVENT_SENDER_HPP
