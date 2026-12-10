/**
 * @file RunRegistry.hpp
 * @brief Idempotent admission of runs, keyed by attempt identifier.
 *
 * Each attempt gets its own directory under the registry root. Creating that
 * directory is the start lock: exactly one caller can create it, so exactly one
 * run is admitted per attempt. Repeated requests for the same attempt receive
 * the stored state and never create a second run.
 *
 * This class only admits runs and records their state. Launching the process
 * is the job of the execution wrapper, which is not part of this component yet.
 */
#ifndef PEACOCK_RUN_REGISTRY_HPP
#define PEACOCK_RUN_REGISTRY_HPP

#include <expected>
#include <filesystem>
#include <string>
#include <string_view>

namespace peacock {

/**
 * @brief Result of a start request.
 */
enum class StartOutcome {
    Created,     ///< This call admitted the attempt; the lock directory was created now.
    Existing,    ///< The attempt was already admitted; the stored state is returned.
    InProgress,  ///< The lock exists but the state is not written yet (concurrent or interrupted start).
};

/**
 * @brief Outcome of RunRegistry::start().
 */
struct StartResult {
    StartOutcome outcome;  ///< What happened to the request.
    std::string state;     ///< State of the attempt; empty when InProgress.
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
 * @brief Filesystem-backed registry of admitted attempts.
 *
 * Layout: `<root>/<attemptId>/state` holds the state of the attempt. The state
 * file is written through a temporary file and a rename, so a reader never sees
 * a partial value.
 *
 * @note Thread-safe for distinct attempt identifiers: admission relies on the
 *       atomicity of directory creation in the filesystem.
 */
class RunRegistry {
public:
    /**
     * @brief Creates a registry rooted at @p root. The directory is created on first use.
     * @param root Directory that holds one subdirectory per attempt.
     */
    explicit RunRegistry(std::filesystem::path root);

    /**
     * @brief Admits the attempt if it is new, otherwise returns its stored state.
     * @param attemptId Identifier of the attempt; see isValidAttemptId().
     * @return The outcome, or an error if the identifier is invalid or the filesystem fails.
     */
    std::expected<StartResult, RunRegistryError> start(std::string_view attemptId);

    /**
     * @brief Checks that an attempt identifier is safe to use as a directory name.
     * @param attemptId Candidate identifier.
     * @return true if the identifier has 1 to 64 characters from `[A-Za-z0-9_-]`.
     */
    static bool isValidAttemptId(std::string_view attemptId);

private:
    std::filesystem::path root_;  ///< Directory that holds one subdirectory per attempt.
};

}  // namespace peacock

#endif  // PEACOCK_RUN_REGISTRY_HPP
