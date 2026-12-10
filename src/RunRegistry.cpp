/**
 * @file RunRegistry.cpp
 * @brief Implementation of peacock::RunRegistry.
 */
#include "Peacock/RunRegistry.hpp"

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

/**
 * @brief Writes @p value to @p target through a temporary file and a rename.
 * @param target Destination file.
 * @param value Text to store.
 * @return true on success.
 */
bool writeAtomically(const std::filesystem::path& target, const std::string& value) {
    const std::filesystem::path temporary = target.string() + ".tmp";
    {
        std::ofstream out(temporary, std::ios::binary | std::ios::trunc);
        if (!out) {
            return false;
        }
        out << value;
        out.flush();
        if (!out) {
            return false;
        }
    }
    std::error_code ec;
    std::filesystem::rename(temporary, target, ec);
    return !ec;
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

}  // namespace

RunRegistry::RunRegistry(std::filesystem::path root) : root_(std::move(root)) {}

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
    if (!found) {
        // Another caller holds the lock but has not written the state yet.
        return StartResult{StartOutcome::InProgress, {}};
    }
    return StartResult{StartOutcome::Existing, state};
}

}  // namespace peacock
