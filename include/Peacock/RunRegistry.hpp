/**
 * @file RunRegistry.hpp
 * @brief Idempotent admission of runs, keyed by attempt identifier.
 *
 * Each attempt gets its own directory under the registry root. Creating that
 * directory is the start lock: exactly one caller can create it, so exactly one
 * run is admitted per attempt. Repeated requests for the same attempt receive
 * the stored state and never create a second run.
 *
 * A lock that has no state file for longer than the orphan timeout is an
 * orphaned start: the agent crashed between taking the lock and recording the
 * state. Such a lock is reported as ORPHANED_START and is never replaced by the
 * agent itself; an operator must declare the attempt dead first.
 *
 * This class only admits runs and records their state. Launching the process
 * is the job of the execution wrapper, which is not part of this component yet.
 */
#ifndef PEACOCK_RUN_REGISTRY_HPP
#define PEACOCK_RUN_REGISTRY_HPP

#include <chrono>
#include <expected>
#include <filesystem>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace peacock {

/**
 * @brief Result of a start request.
 */
enum class StartOutcome {
    Created,       ///< This call admitted the attempt; the lock directory was created now.
    Existing,      ///< The attempt was already admitted; the stored state is returned.
    InProgress,    ///< The lock exists, has no state yet, and is younger than the orphan timeout.
    OrphanedStart, ///< The lock exists with no state and is older than the orphan timeout.
};

/**
 * @brief Outcome of RunRegistry::start().
 */
struct StartResult {
    StartOutcome outcome;  ///< What happened to the request.
    std::string state;     ///< State of the attempt; empty when InProgress or OrphanedStart.
};

/**
 * @brief One entry returned by RunRegistry::list().
 */
struct RunSummary {
    std::string attemptId;  ///< Identifier of the attempt.
    std::string state;      ///< Stored state, or ORPHANED_START / STARTING when no state exists.
};

/**
 * @brief Error returned by RunRegistry operations.
 */
enum class RunRegistryErrorCode {
    InvalidAttemptId,  ///< The identifier is empty, too long, or contains characters not allowed.
    IoError,           ///< The filesystem could not create or read the registry entry.
};

/**
 * @brief Error returned by RunRegistry operations.
 */
struct RunRegistryError {
    RunRegistryErrorCode code;  ///< Error category.
    std::string message;        ///< Human-readable detail.
};

/**
 * @brief Hook called before a state change is written.
 * @details Returning an error cancels the change: the stored state keeps its previous value. The agent
 *          uses it to log a transition before applying it, so no state exists that was never reported.
 */
using StateObserver =
    std::function<std::expected<void, std::string>(std::string_view attemptId, std::string_view state)>;

/**
 * @brief Filesystem-backed registry of admitted attempts.
 *
 * Layout: `<root>/<attemptId>/state` holds the state of the attempt. The state
 * file is written through a temporary file and a rename, so a reader never sees
 * a partial value. The age of a lock is the modification time of its directory,
 * which stays fixed while the directory is empty.
 *
 * @note Thread-safe for distinct attempt identifiers: admission relies on the
 *       atomicity of directory creation in the filesystem.
 */
class RunRegistry {
public:
    /**
     * @brief Creates a registry rooted at @p root. The directory is created on first use.
     * @param root Directory that holds one subdirectory per attempt.
     * @param orphanTimeout Age after which a lock without state is ORPHANED_START.
     */
    RunRegistry(std::filesystem::path root, std::chrono::seconds orphanTimeout);

    /**
     * @brief Admits the attempt if it is new, otherwise returns its stored state.
     * @param attemptId Identifier of the attempt; see isValidAttemptId().
     * @return The outcome, or an error if the identifier is invalid or the filesystem fails.
     */
    std::expected<StartResult, RunRegistryError> start(std::string_view attemptId);

    /**
     * @brief Lists every attempt under the root, sorted by identifier.
     * @return One summary per valid attempt directory, or an error if the root cannot be read.
     */
    std::expected<std::vector<RunSummary>, RunRegistryError> list() const;

    /**
     * @brief Replaces the stored state of an existing attempt.
     *
     * Used by startup reconciliation. The write is atomic, so a reader never sees a partial state.
     * @param attemptId Identifier of an attempt that has a directory under the root.
     * @param state New state text.
     * @return Nothing on success, or an error if the identifier is invalid or the attempt does not exist.
     */
    std::expected<void, RunRegistryError> setState(std::string_view attemptId, std::string_view state);

    /**
     * @brief Installs the hook called before every state change; an empty function removes it.
     * @param observer Hook to install.
     */
    void setStateObserver(StateObserver observer);

    /**
     * @brief Directory that holds one subdirectory per attempt.
     * @return The registry root.
     */
    const std::filesystem::path& root() const { return root_; }

    /**
     * @brief Checks that an attempt identifier is safe to use as a directory name.
     * @param attemptId Candidate identifier.
     * @return true if the identifier has 1 to 64 characters from `[A-Za-z0-9_-]`.
     */
    static bool isValidAttemptId(std::string_view attemptId);

private:
    std::filesystem::path root_;          ///< Directory that holds one subdirectory per attempt.
    std::chrono::seconds orphanTimeout_;  ///< Age after which a stateless lock is orphaned.
    StateObserver observer_;              ///< Optional hook run before each state write.
};

}  // namespace peacock

#endif  // PEACOCK_RUN_REGISTRY_HPP
