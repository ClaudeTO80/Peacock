/**
 * @file AttemptRecovery.cpp
 * @brief Implementation of peacock::recoverAttempt and its parsers.
 */
#include "Peacock/AttemptRecovery.hpp"

#include "Peacock/AtomicFile.hpp"

#include <charconv>
#include <cstddef>
#include <fstream>
#include <iterator>
#include <string_view>
#include <system_error>
#include <vector>

namespace peacock {

namespace {

constexpr std::string_view kVersion = "v1";
constexpr const char* kIdentityFile = "identity";
constexpr const char* kExitCodeFile = "exitcode";
constexpr const char* kCancelFile = "cancel_requested";

/**
 * @brief Index of the starttime among the fields that follow `comm` in /proc/<pid>/stat.
 *
 * Field 3 (state) is index 0 here, so field 22 (starttime) is index 19.
 */
constexpr std::size_t kStartTimeIndexAfterComm = 19;

/**
 * @brief Removes trailing CR and LF characters from a file content.
 * @param text Text to trim in place.
 */
void trimLineEnd(std::string& text) {
    while (!text.empty() && (text.back() == '\n' || text.back() == '\r')) {
        text.pop_back();
    }
}

/**
 * @brief Splits a string on single spaces, keeping empty fields.
 * @param text Text to split.
 * @return The fields in order.
 */
std::vector<std::string_view> splitSpaces(std::string_view text) {
    std::vector<std::string_view> fields;
    std::size_t start = 0;
    while (true) {
        const std::size_t end = text.find(' ', start);
        fields.push_back(text.substr(start, end == std::string_view::npos ? end : end - start));
        if (end == std::string_view::npos) {
            break;
        }
        start = end + 1;
    }
    return fields;
}

/**
 * @brief Parses a whole string as a signed integer.
 * @param text Text to parse; must be consumed entirely.
 * @return The value, or nothing.
 */
std::optional<std::int64_t> parseSigned(std::string_view text) {
    std::int64_t value = 0;
    const auto* last = text.data() + text.size();
    const auto [ptr, ec] = std::from_chars(text.data(), last, value);
    if (ec != std::errc{} || ptr != last) {
        return std::nullopt;
    }
    return value;
}

/**
 * @brief Parses a whole string as an unsigned integer.
 * @param text Text to parse; must be consumed entirely.
 * @return The value, or nothing.
 */
std::optional<std::uint64_t> parseUnsigned(std::string_view text) {
    std::uint64_t value = 0;
    const auto* last = text.data() + text.size();
    const auto [ptr, ec] = std::from_chars(text.data(), last, value);
    if (ec != std::errc{} || ptr != last) {
        return std::nullopt;
    }
    return value;
}

/**
 * @brief Reads a whole file.
 * @param path File to read.
 * @return The content, or nothing if the file does not exist. A file that exists
 *         but cannot be opened yields an empty string, which fails to parse and
 *         is therefore reported as Corrupt by the caller.
 */
std::optional<std::string> readFile(const std::filesystem::path& path) {
    std::error_code ec;
    if (!std::filesystem::exists(path, ec)) {
        return std::nullopt;
    }
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        return std::string{};
    }
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

}  // namespace

std::optional<std::uint64_t> linuxProcessStartTime(std::int64_t pid) {
    if (pid <= 0) {
        return std::nullopt;
    }
    std::ifstream in("/proc/" + std::to_string(pid) + "/stat");
    if (!in) {
        return std::nullopt;
    }
    std::string line((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    // comm is wrapped in parentheses and may contain spaces or parentheses itself,
    // so the fields that follow start after the last ')'.
    const std::size_t close = line.rfind(')');
    if (close == std::string::npos || close + 2 > line.size()) {
        return std::nullopt;
    }
    const auto fields = splitSpaces(std::string_view(line).substr(close + 2));
    if (fields.size() <= kStartTimeIndexAfterComm) {
        return std::nullopt;
    }
    return parseUnsigned(fields[kStartTimeIndexAfterComm]);
}

std::expected<ProcessIdentity, std::string> parseIdentity(const std::string& text) {
    std::string line = text;
    trimLineEnd(line);
    const auto fields = splitSpaces(line);
    if (fields.size() != 3) {
        return std::unexpected("identity must have 3 fields");
    }
    if (fields[0] != kVersion) {
        return std::unexpected("unknown identity version");
    }
    const auto pid = parseSigned(fields[1]);
    if (!pid || *pid <= 0) {
        return std::unexpected("identity pid must be a positive integer");
    }
    const auto start = parseUnsigned(fields[2]);
    if (!start) {
        return std::unexpected("identity starttime must be an unsigned integer");
    }
    return ProcessIdentity{*pid, *start};
}

std::expected<ExitRecord, std::string> parseExitCode(const std::string& text) {
    std::string line = text;
    trimLineEnd(line);
    const auto fields = splitSpaces(line);
    if (fields.size() != 3) {
        return std::unexpected("exitcode must have 3 fields");
    }
    if (fields[0] != kVersion) {
        return std::unexpected("unknown exitcode version");
    }
    const auto code = parseSigned(fields[1]);
    if (!code || *code < INT32_MIN || *code > INT32_MAX) {
        return std::unexpected("exitcode must be a 32-bit integer");
    }
    ExitReason reason{};
    if (fields[2] == "EXITED") {
        reason = ExitReason::Exited;
    } else if (fields[2] == "KILLED_BY_REQUEST") {
        reason = ExitReason::KilledByRequest;
    } else if (fields[2] == "SIGNALED") {
        reason = ExitReason::Signaled;
    } else {
        return std::unexpected("unknown exit reason");
    }
    return ExitRecord{static_cast<int>(*code), reason};
}

std::string_view stateName(RecoveryOutcome outcome) {
    switch (outcome) {
        case RecoveryOutcome::Terminated:
            return "TERMINATED";
        case RecoveryOutcome::Running:
            return "RUNNING";
        case RecoveryOutcome::NotConfirmed:
            return "NOT_CONFIRMED";
        case RecoveryOutcome::Corrupt:
            return "CORRUPT";
        case RecoveryOutcome::NotStarted:
            return "";
    }
    return "";
}

std::expected<ReconcileReport, RunRegistryError> reconcileRuns(RunRegistry& registry,
                                                               const ProcessProbe& probe) {
    const auto runs = registry.list();
    if (!runs) {
        return std::unexpected(runs.error());
    }
    ReconcileReport report;
    for (const auto& run : *runs) {
        ++report.examined;
        // TERMINATED is final: its exitcode is never removed, so it is never rewritten.
        if (run.state == "TERMINATED") {
            continue;
        }
        const std::filesystem::path attemptDir = registry.root() / run.attemptId;
        const Recovery recovery = recoverAttempt(attemptDir, probe);

        // ACCEPTED with no identity and no exitcode: the launch was never confirmed, because the agent stopped
        // before the wrapper wrote identity. The wrapper may still be alive and start the job later, so the cancel
        // marker is written first: if the job starts, the wrapper stops it. Only then is START_FAIL recorded, which
        // frees the slot. The reverse order would let a late job run while the state says it has failed.
        if (run.state == "ACCEPTED" && recovery.outcome == RecoveryOutcome::NotStarted) {
            if (const auto marked = writeFileAtomic(attemptDir / kCancelFile, ""); !marked) {
                return std::unexpected(RunRegistryError{RunRegistryErrorCode::IoError,
                                                        "cannot mark unconfirmed launch: " + marked.error()});
            }
            const auto failed = registry.setState(run.attemptId, "START_FAIL");
            if (!failed) {
                return std::unexpected(failed.error());
            }
            ++report.updated;
            continue;
        }

        // START_FAIL is a declared failure: it stays until the exitcode is written. If a job for it shows up
        // (a wrapper that started late), the job is stopped and is never reported RUNNING.
        if (run.state == "START_FAIL" && recovery.outcome != RecoveryOutcome::Terminated) {
            std::error_code ec;
            if (recovery.identity && !std::filesystem::exists(attemptDir / kCancelFile, ec)) {
                if (const auto marked = writeFileAtomic(attemptDir / kCancelFile, ""); !marked) {
                    return std::unexpected(RunRegistryError{RunRegistryErrorCode::IoError,
                                                            "cannot stop job of failed start: " + marked.error()});
                }
            }
            continue;
        }

        const std::string_view target = stateName(recovery.outcome);
        if (target.empty() || target == run.state) {
            continue;
        }
        const auto written = registry.setState(run.attemptId, target);
        if (!written) {
            return std::unexpected(written.error());
        }
        ++report.updated;
    }
    return report;
}

Recovery recoverAttempt(const std::filesystem::path& attemptDir, const ProcessProbe& probe) {
    // 1. A valid exitcode settles the attempt. It is written last, atomically.
    if (const auto exitText = readFile(attemptDir / kExitCodeFile)) {
        auto exitRecord = parseExitCode(*exitText);
        if (!exitRecord) {
            return Recovery{RecoveryOutcome::Corrupt, std::nullopt, std::nullopt,
                            "exitcode: " + exitRecord.error()};
        }
        return Recovery{RecoveryOutcome::Terminated, *exitRecord, std::nullopt, {}};
    }

    // 2-4. Without exitcode, the identity decides.
    const auto identityText = readFile(attemptDir / kIdentityFile);
    if (!identityText) {
        return Recovery{RecoveryOutcome::NotStarted, std::nullopt, std::nullopt, {}};
    }
    const auto identity = parseIdentity(*identityText);
    if (!identity) {
        return Recovery{RecoveryOutcome::Corrupt, std::nullopt, std::nullopt,
                        "identity: " + identity.error()};
    }

    // A live pid with a different start time is a recycled pid: not our process.
    const auto liveStart = probe(identity->pid);
    if (liveStart && *liveStart == identity->startTime) {
        return Recovery{RecoveryOutcome::Running, std::nullopt, *identity, {}};
    }
    return Recovery{RecoveryOutcome::NotConfirmed, std::nullopt, *identity, {}};
}

}  // namespace peacock
