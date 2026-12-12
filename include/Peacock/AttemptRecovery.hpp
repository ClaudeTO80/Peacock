/**
 * @file AttemptRecovery.hpp
 * @brief Reconstructs the state of an attempt from the files written by its wrapper.
 *
 * The agent does not trust its own memory after a restart. For each attempt it
 * reads the wrapper files (`identity`, `exitcode`) and decides what happened,
 * following the order in docs/Peacock-wrapper-formato-file.md, section 6:
 *   1. a valid `exitcode` means the attempt has terminated;
 *   2. a valid `identity` whose process is alive means the attempt is running;
 *   3. a valid `identity` whose process is gone means termination is not
 *      confirmed by the wrapper, so the attempt stays open for the dispatcher;
 *   4. no `identity` means the wrapper never started.
 * A file with an unknown version or a malformed body is Corrupt, never guessed.
 */
#ifndef PEACOCK_ATTEMPT_RECOVERY_HPP
#define PEACOCK_ATTEMPT_RECOVERY_HPP

#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>

#include "Peacock/RunRegistry.hpp"

namespace peacock {

/**
 * @brief Identity of an OS process: its pid and its start time.
 *
 * The pair distinguishes a live process from a recycled pid. The start time
 * unit is platform specific; on Linux it is the clock-tick value of field 22 of
 * `/proc/<pid>/stat`.
 */
struct ProcessIdentity {
    std::int64_t pid{0};        ///< Process identifier, positive.
    std::uint64_t startTime{0}; ///< Platform start time of the process.

    bool operator==(const ProcessIdentity&) const = default;
};

/**
 * @brief Reason recorded in `exitcode`.
 */
enum class ExitReason {
    Exited,           ///< The process exited on its own.
    KilledByRequest,  ///< The process was stopped after a cancel request.
    Signaled,         ///< The process was terminated by a signal.
};

/**
 * @brief Content of a valid `exitcode` file.
 */
struct ExitRecord {
    int exitCode{0};     ///< Exit code of the process.
    ExitReason reason{ExitReason::Exited};  ///< Why the process ended.
};

/**
 * @brief Recovered state of one attempt.
 */
enum class RecoveryOutcome {
    Terminated,           ///< A valid exitcode exists.
    Running,              ///< identity exists and its process is alive.
    NotConfirmed,         ///< identity exists, its process is gone, and no exitcode exists.
    NotStarted,           ///< No identity and no exitcode: the wrapper never started.
    Corrupt,              ///< A wrapper file is unreadable, has an unknown version, or is malformed.
};

/**
 * @brief Result of recovering one attempt.
 */
struct Recovery {
    RecoveryOutcome outcome{RecoveryOutcome::NotStarted};  ///< Decision.
    std::optional<ExitRecord> exit;          ///< Set when outcome is Terminated.
    std::optional<ProcessIdentity> identity; ///< Set when outcome is Running or NotConfirmed.
    std::string detail;                      ///< Human-readable detail, mainly for Corrupt.
};

/**
 * @brief Returns the start time of a live process, or nothing if it does not exist.
 *
 * Injected so that tests can control liveness without starting processes.
 */
using ProcessProbe = std::function<std::optional<std::uint64_t>(std::int64_t pid)>;

/**
 * @brief Probe that reads `/proc/<pid>/stat` on Linux.
 * @param pid Process identifier.
 * @return The start time of the process, or nothing if it does not exist or cannot be read.
 */
std::optional<std::uint64_t> linuxProcessStartTime(std::int64_t pid);

/**
 * @brief Parses the content of an `identity` file: `v1 <pid> <starttime>`.
 * @param text File content.
 * @return The identity, or an error message.
 */
std::expected<ProcessIdentity, std::string> parseIdentity(const std::string& text);

/**
 * @brief Parses the content of an `exitcode` file: `v1 <exitcode> <reason>`.
 * @param text File content.
 * @return The record, or an error message.
 */
std::expected<ExitRecord, std::string> parseExitCode(const std::string& text);

/**
 * @brief Decides the state of one attempt from its wrapper files.
 * @param attemptDir Attempt directory that contains `identity` and `exitcode`.
 * @param probe Liveness check for a process identity.
 * @return The recovered state.
 */
Recovery recoverAttempt(const std::filesystem::path& attemptDir, const ProcessProbe& probe);

/**
 * @brief Stored state name for a recovery outcome.
 * @param outcome Recovery outcome.
 * @return `RUNNING`, `TERMINATED`, `NOT_CONFIRMED` or `CORRUPT`; empty for NotStarted,
 *         which leaves the stored state unchanged.
 */
std::string_view stateName(RecoveryOutcome outcome);

/**
 * @brief Summary of one reconciliation pass.
 */
struct ReconcileReport {
    std::size_t examined{0};  ///< Attempts read from the registry.
    std::size_t updated{0};   ///< Attempts whose stored state was changed.
};

/**
 * @brief Brings the stored state of every attempt in line with its wrapper files.
 *
 * Run at agent startup and then on every monitor pass. A TERMINATED
 * attempt is final and is never rewritten. Other attempts are recomputed.
 * An attempt with no wrapper files is left unchanged, except that an ACCEPTED
 * attempt with no identity and no exitcode is an unconfirmed launch: it gets the
 * cancel marker (so a wrapper that starts late stops its job) and becomes START_FAIL.
 * A START_FAIL attempt stays START_FAIL until its exitcode is written; a job that
 * appears for it is stopped and is never reported RUNNING.
 *
 * @param registry Registry whose attempts are reconciled.
 * @param probe Liveness check for process identities.
 * @return The report, or the registry error if it cannot be read or written.
 */
std::expected<ReconcileReport, RunRegistryError> reconcileRuns(RunRegistry& registry,
                                                               const ProcessProbe& probe);

}  // namespace peacock

#endif  // PEACOCK_ATTEMPT_RECOVERY_HPP
