/**
 * @file RunRegistry.cpp
 * @brief Implementation of peacock::RunRegistry.
 */
#include "Peacock/RunRegistry.hpp"

#include "Peacock/AtomicFile.hpp"

#include <algorithm>
#include <cstddef>
#include <fstream>
#include <iterator>
#include <string>
#include <system_error>
#include <utility>

namespace peacock {

namespace {

constexpr std::size_t kMaxAttemptIdLength = 64;
constexpr const char* kStateFile = "state";
constexpr const char* kInitialState = "ACCEPTED";
constexpr const char* kOrphanedState = "ORPHANED_START";
constexpr const char* kStartingState = "STARTING";

/**
 * @brief Writes @p value to @p target atomically and durably.
 * @details Delegates to peacock::writeFileAtomic, which flushes to disk with fsync(2) before the rename.
 *          A state written without the flush could be left empty after a power loss, and an empty state
 *          would then be read as an existing attempt with no state.
 * @param target Destination file.
 * @param value Text to store.
 * @return true on success.
 */
bool writeAtomically(const std::filesystem::path& target, const std::string& value) {
    return writeFileAtomic(target, value).has_value();
}

/**
 * @brief Reads the stored state of an attempt.
 * @param stateFile Path to the state file.
 * @return A pair: found is false when the file does not exist; otherwise state
 *         holds the stored text.
 */
std::pair<bool, std::string> readState(const std::filesystem::path& stateFile) {
    std::ifstream in(stateFile, std::ios::binary);
    if (!in) {
        return {false, {}};
    }
    std::string value((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    return {true, value};
}

/**
 * @brief Measures how long a lock directory has existed.
 * @param lockDir Attempt directory used as the lock.
 * @return The age in seconds, or an error message if the time cannot be read.
 */
std::expected<std::chrono::seconds, std::string> lockAge(const std::filesystem::path& lockDir) {
    std::error_code ec;
    const auto modified = std::filesystem::last_write_time(lockDir, ec);
    if (ec) {
        return std::unexpected(ec.message());
    }
    const auto age = std::filesystem::file_time_type::clock::now() - modified;
    return std::chrono::duration_cast<std::chrono::seconds>(age);
}

}  // namespace

RunRegistry::RunRegistry(std::filesystem::path root, std::chrono::seconds orphanTimeout)
    : root_(std::move(root)), orphanTimeout_(orphanTimeout) {}

bool RunRegistry::isValidAttemptId(std::string_view attemptId) {
    if (attemptId.empty() || attemptId.size() > kMaxAttemptIdLength) {
        return false;
    }
    for (const char c : attemptId) {
        const bool allowed = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                             (c >= '0' && c <= '9') || c == '_' || c == '-';
        if (!allowed) {
            return false;
        }
    }
    return true;
}

std::expected<StartResult, RunRegistryError> RunRegistry::start(std::string_view attemptId) {
    if (!isValidAttemptId(attemptId)) {
        return std::unexpected(RunRegistryError{
            RunRegistryErrorCode::InvalidAttemptId,
            "attemptId must be 1 to 64 characters from [A-Za-z0-9_-]"});
    }

    std::error_code ec;
    std::filesystem::create_directories(root_, ec);
    if (ec) {
        return std::unexpected(RunRegistryError{
            RunRegistryErrorCode::IoError, "cannot create registry root: " + ec.message()});
    }

    const std::filesystem::path attemptDir = root_ / std::string(attemptId);
    const std::filesystem::path stateFile = attemptDir / kStateFile;

    // Creating the directory is the start lock: only one caller succeeds.
    const bool created = std::filesystem::create_directory(attemptDir, ec);
    if (ec) {
        return std::unexpected(RunRegistryError{
            RunRegistryErrorCode::IoError, "cannot create attempt directory: " + ec.message()});
    }

    if (created) {
        if (!writeAtomically(stateFile, kInitialState)) {
            // Nothing was admitted: release the lock so a later request can retry.
            std::error_code cleanup;
            std::filesystem::remove_all(attemptDir, cleanup);
            return std::unexpected(RunRegistryError{
                RunRegistryErrorCode::IoError, "cannot write attempt state"});
        }
        return StartResult{StartOutcome::Created, kInitialState};
    }

    const auto [found, state] = readState(stateFile);
    if (found) {
        return StartResult{StartOutcome::Existing, state};
    }

    // The lock exists without a state: either a concurrent start is finishing,
    // or the agent died between the two steps.
    const auto age = lockAge(attemptDir);
    if (!age) {
        return std::unexpected(RunRegistryError{
            RunRegistryErrorCode::IoError, "cannot read lock age: " + age.error()});
    }
    if (*age >= orphanTimeout_) {
        return StartResult{StartOutcome::OrphanedStart, {}};
    }
    return StartResult{StartOutcome::InProgress, {}};
}

void RunRegistry::setStateObserver(StateObserver observer) {
    observer_ = std::move(observer);
}

std::expected<void, RunRegistryError> RunRegistry::setState(std::string_view attemptId,
                                                           std::string_view state) {
    if (!isValidAttemptId(attemptId)) {
        return std::unexpected(RunRegistryError{
            RunRegistryErrorCode::InvalidAttemptId,
            "attemptId must be 1 to 64 characters from [A-Za-z0-9_-]"});
    }
    const std::filesystem::path attemptDir = root_ / std::string(attemptId);
    std::error_code ec;
    if (!std::filesystem::is_directory(attemptDir, ec)) {
        return std::unexpected(RunRegistryError{
            RunRegistryErrorCode::IoError, "attempt does not exist"});
    }
    if (observer_) {
        if (auto observed = observer_(attemptId, state); !observed) {
            return std::unexpected(RunRegistryError{
                RunRegistryErrorCode::IoError, "state not recorded: " + observed.error()});
        }
    }
    if (!writeAtomically(attemptDir / kStateFile, std::string(state))) {
        return std::unexpected(RunRegistryError{
            RunRegistryErrorCode::IoError, "cannot write attempt state"});
    }
    return {};
}

std::expected<std::vector<RunSummary>, RunRegistryError> RunRegistry::list() const {
    std::vector<RunSummary> runs;
    std::error_code ec;
    if (!std::filesystem::exists(root_, ec)) {
        return runs;  // no attempt has been admitted yet
    }
    std::filesystem::directory_iterator it(root_, ec);
    if (ec) {
        return std::unexpected(RunRegistryError{
            RunRegistryErrorCode::IoError, "cannot read registry root: " + ec.message()});
    }
    for (const auto& entry : it) {
        std::error_code entryEc;
        if (!entry.is_directory(entryEc)) {
            continue;
        }
        const std::string attemptId = entry.path().filename().string();
        if (!isValidAttemptId(attemptId)) {
            continue;
        }
        const auto [found, state] = readState(entry.path() / kStateFile);
        if (found) {
            runs.push_back({attemptId, state});
            continue;
        }
        const auto age = lockAge(entry.path());
        const bool orphaned = age && *age >= orphanTimeout_;
        runs.push_back({attemptId, orphaned ? kOrphanedState : kStartingState});
    }
    std::sort(runs.begin(), runs.end(), [](const RunSummary& a, const RunSummary& b) {
        return a.attemptId < b.attemptId;
    });
    return runs;
}

}  // namespace peacock
