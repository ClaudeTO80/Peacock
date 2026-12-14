/**
 * @file RunStore.hpp
 * @brief The dispatcher's record of runs and their attempts, kept in a database.
 *
 * A run is a job submitted to the dispatcher. It waits in state QUEUED until an agent can take it; then one attempt
 * is sent to an agent and the run is DISPATCHED. The attempt's state comes back from the agent in its events. Each
 * attempt has its own identifier, so an agent that receives the same attempt twice does not start it twice.
 *
 * Transitions are decided here, in one place, so that every writer applies the same rules:
 *  - an attempt whose start is refused for lack of capacity (503) is closed as REFUSED and the run returns to QUEUED;
 *  - an attempt whose launch failed (START_FAIL) returns the run to QUEUED, up to a limit of attempts;
 *  - TERMINATED is final for the attempt; for the run it is TERMINATED, or CANCELLED if a cancel was requested.
 * The exit code is not yet mapped to a run outcome (see docs/Peacock-macchina-a-stati.md, decision P4).
 */
#ifndef PEACOCK_RUN_STORE_HPP
#define PEACOCK_RUN_STORE_HPP

#include "Peacock/JobSpec.hpp"

#include <TK4CPP/DB/DB.h>

#include <cstdint>
#include <expected>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace peacock {

/// Run states on the dispatcher.
namespace run_state {
inline constexpr const char* kQueued = "QUEUED";
inline constexpr const char* kDispatched = "DISPATCHED";
inline constexpr const char* kTerminated = "TERMINATED";
inline constexpr const char* kCancelled = "CANCELLED";
inline constexpr const char* kInfra = "INFRA";
inline constexpr const char* kRejected = "REJECTED";
inline constexpr const char* kAgentRevoked = "AGENT_REVOKED";
}  // namespace run_state

/// A run as stored.
struct RunRecord {
    std::string runId;          ///< Identifier chosen by the dispatcher.
    std::string submissionId;   ///< Identifier chosen by the client; repeating it returns the same run.
    std::string specJson;       ///< The expanded job, as sent to agents.
    std::int64_t ramMb = 0;     ///< Memory estimate of the job.
    std::int64_t priority = 0;  ///< Base priority of the job.
    std::string requiredOs;     ///< Operating system the machine must have; empty: any.
    std::vector<std::string> requiredTags;  ///< Tags the machine must have.
    std::int64_t retries = 0;   ///< Attempts that were lost or failed to start, and were retried.
    std::int64_t submittedMs = 0;
    std::string state;          ///< One of run_state.
    std::string reason;         ///< Why the run is in its state, when that is useful (for example NO_CAPACITY).
    bool cancelRequested = false;
};

/// An attempt of a run on one agent.
struct AttemptRecord {
    std::string attemptId;  ///< `<runId>-a<number>`: unique, so the agent treats each attempt separately.
    std::string runId;
    std::int64_t number = 0;
    std::string agentId;
    std::string state;      ///< The agent's state of the attempt, or DISPATCHED / REFUSED / REJECTED on the dispatcher.
    bool confirmed = false; ///< The agent has accepted the attempt (2xx on start, or an event for it).
};

/// Result of a submission.
struct Submitted {
    std::string runId;
    bool created = false;   ///< False when the submission identifier was already known with the same job.
    bool conflict = false;  ///< The identifier was already used for a different job; runId is empty.
};

/// Attempt-level states the dispatcher stores itself, in addition to the agent's states.
namespace attempt_state {
inline constexpr const char* kDispatched = "DISPATCHED";
inline constexpr const char* kRefused = "REFUSED";
inline constexpr const char* kRejected = "REJECTED";
inline constexpr const char* kAgentRevoked = "AGENT_REVOKED";
inline constexpr const char* kDeclaredDead = "DECLARED_DEAD";
}  // namespace attempt_state

/**
 * @brief Database of runs and attempts. Every method is thread-safe.
 */
class RunStore {
public:
    /**
     * @brief Opens (and creates if needed) the database file.
     * @param dbFile SQLite file.
     * @return The store, or a message if the database cannot be opened or its schema created.
     */
    static std::expected<std::unique_ptr<RunStore>, std::string> open(const std::filesystem::path& dbFile);

    RunStore(const RunStore&) = delete;
    RunStore& operator=(const RunStore&) = delete;

    /**
     * @brief Records a submission. A repeated submission identifier with the same job returns the stored run;
     *        with a different job it is a conflict.
     * @param submissionId Client identifier, 1 to 64 characters of `[A-Za-z0-9_-]`.
     * @param job The expanded job.
     * @param nowMs Submission time, milliseconds since the Unix epoch.
     */
    [[nodiscard]] std::expected<Submitted, std::string> submit(std::string_view submissionId, const JobSpec& job,
                                                               std::int64_t nowMs);

    /** @brief The run, or std::nullopt if it does not exist. */
    [[nodiscard]] std::expected<std::optional<RunRecord>, std::string> run(std::string_view runId);

    /** @brief Attempts of a run, in order of their number. */
    [[nodiscard]] std::expected<std::vector<AttemptRecord>, std::string> attempts(std::string_view runId);

    /** @brief The attempt, or std::nullopt if it does not exist. */
    [[nodiscard]] std::expected<std::optional<AttemptRecord>, std::string> attempt(std::string_view attemptId);

    /** @brief Runs in state QUEUED, highest priority first, then oldest first. */
    [[nodiscard]] std::expected<std::vector<RunRecord>, std::string> queued();

    /**
     * @brief Creates the next attempt of a QUEUED run for @p agentId and marks the run DISPATCHED.
     * @details Fails with a message if the run is not QUEUED any more (for example it was cancelled meanwhile).
     */
    [[nodiscard]] std::expected<AttemptRecord, std::string> beginAttempt(std::string_view runId,
                                                                         std::string_view agentId,
                                                                         std::int64_t nowMs);

    /** @brief Attempts whose start has not been accepted yet, for a DISPATCHED run. */
    [[nodiscard]] std::expected<std::vector<AttemptRecord>, std::string> unconfirmed();

    /** @brief Marks an attempt as accepted by its agent. */
    [[nodiscard]] std::expected<void, std::string> confirm(std::string_view attemptId);

    /** @brief Closes an attempt with a dispatcher-side state (REFUSED, REJECTED) and sets the run's state and reason. */
    [[nodiscard]] std::expected<void, std::string> closeAttempt(std::string_view attemptId, std::string_view state,
                                                                std::string_view runState, std::string_view reason);

    /**
     * @brief Records that an agent was revoked: its unfinished attempts and the DISPATCHED runs they serve
     *        become AGENT_REVOKED, which is final. A QUEUED run stays QUEUED and is not sent to the revoked agent.
     * @details Idempotent. The attempt may still be running on the agent; the run is not retried elsewhere.
     */
    [[nodiscard]] std::expected<void, std::string> revokeAgent(std::string_view agentId);

    /** @brief True if revokeAgent was called for this agent. */
    [[nodiscard]] std::expected<bool, std::string> agentRevoked(std::string_view agentId);

    /**
     * @brief Records that an operator declared an agent dead, and settles its unfinished attempts.
     * @details Each DISPATCHED run served by the agent gets one more retry: it goes back to QUEUED while the
     *          retries stay below @p maxAttempts, and becomes INFRA otherwise. The attempts become DECLARED_DEAD,
     *          which is final. The declaration keeps its first actor and reason.
     * @return The number of runs that were settled.
     */
    [[nodiscard]] std::expected<std::size_t, std::string> declareAgentDead(std::string_view agentId,
                                                                          std::string_view actor,
                                                                          std::string_view reason,
                                                                          std::int64_t nowMs,
                                                                          std::int64_t maxAttempts);

    /** @brief True if the agent was revoked or declared dead: it receives no more work. */
    [[nodiscard]] std::expected<bool, std::string> agentExcluded(std::string_view agentId);

    /** @brief Sets the reason of a QUEUED run, for example UNSATISFIABLE or NO_CAPACITY. */
    [[nodiscard]] std::expected<void, std::string> setQueuedReason(std::string_view runId, std::string_view reason);

    /**
     * @brief Cancels a QUEUED run at once, or records the request for a DISPATCHED one.
     * @return The run's state after the call, or an error if the run does not exist or is already final.
     */
    [[nodiscard]] std::expected<std::string, std::string> requestCancel(std::string_view runId);

    /**
     * @brief Latest attempts of DISPATCHED runs that were asked to cancel and are not final yet.
     */
    [[nodiscard]] std::expected<std::vector<AttemptRecord>, std::string> attemptsToCancel();

    /**
     * @brief Applies a state reported by an agent for one of its attempts.
     * @details Unknown attempts and attempts of another agent are ignored. An attempt that is already final is
     *          not changed again, so a repeated event has no effect.
     * @param maxStartFailures Start failures after which a run is INFRA instead of being queued again.
     */
    [[nodiscard]] std::expected<void, std::string> applyAgentState(std::string_view agentId,
                                                                   std::string_view attemptId,
                                                                   std::string_view state,
                                                                   std::int64_t maxStartFailures);

private:
    explicit RunStore(std::unique_ptr<TK4CPP::DB::IConnection> connection);

    std::mutex mutex_;
    std::unique_ptr<TK4CPP::DB::IConnection> conn_;
};

}  // namespace peacock

#endif  // PEACOCK_RUN_STORE_HPP
