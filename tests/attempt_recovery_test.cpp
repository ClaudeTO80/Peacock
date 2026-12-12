/**
 * @file attempt_recovery_test.cpp
 * @brief Unit tests for peacock::recoverAttempt and its parsers. Uses a minimal harness.
 */
#include "Peacock/AttemptRecovery.hpp"

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>

#ifdef __linux__
#include <sys/prctl.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace {

int g_failures = 0;
int g_checks = 0;

#define CHECK(cond)                                                              \
    do {                                                                         \
        ++g_checks;                                                              \
        if (!(cond)) {                                                           \
            ++g_failures;                                                        \
            std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); \
        }                                                                        \
    } while (0)

using peacock::ProcessProbe;
using peacock::RecoveryOutcome;

/**
 * @brief Returns a fresh, empty attempt directory.
 * @param name Test case name.
 * @return Path of the created directory.
 */
std::filesystem::path freshAttempt(const char* name) {
    auto dir = std::filesystem::temp_directory_path() / "peacock_attempt_recovery_tests" / name;
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    return dir;
}

void writeFile(const std::filesystem::path& path, const std::string& text) {
    std::ofstream(path, std::ios::binary) << text;
}

/// Probe for a process that does not exist.
ProcessProbe noProcess() {
    return [](std::int64_t) -> std::optional<std::uint64_t> { return std::nullopt; };
}

/**
 * @brief Probe for a live process with a fixed start time.
 * @param startTime Start time the process reports.
 */
ProcessProbe liveProcess(std::uint64_t startTime) {
    return [startTime](std::int64_t) -> std::optional<std::uint64_t> { return startTime; };
}

void testParseIdentity() {
    auto ok = peacock::parseIdentity("v1 4242 987654\n");
    CHECK(ok.has_value());
    if (ok) {
        CHECK(ok->pid == 4242);
        CHECK(ok->startTime == 987654);
    }
    CHECK(!peacock::parseIdentity("v2 4242 987654").has_value());
    CHECK(!peacock::parseIdentity("v1 0 987654").has_value());
    CHECK(!peacock::parseIdentity("v1 -3 987654").has_value());
    CHECK(!peacock::parseIdentity("v1 4242 abc").has_value());
    CHECK(!peacock::parseIdentity("v1 4242").has_value());
    CHECK(!peacock::parseIdentity("v1 4242 1 extra").has_value());
    CHECK(!peacock::parseIdentity("").has_value());
}

void testParseExitCode() {
    auto exited = peacock::parseExitCode("v1 0 EXITED\n");
    CHECK(exited.has_value() && exited->exitCode == 0 &&
          exited->reason == peacock::ExitReason::Exited);
    auto killed = peacock::parseExitCode("v1 137 KILLED_BY_REQUEST");
    CHECK(killed.has_value() && killed->reason == peacock::ExitReason::KilledByRequest);
    auto signaled = peacock::parseExitCode("v1 -9 SIGNALED");
    CHECK(signaled.has_value() && signaled->exitCode == -9 &&
          signaled->reason == peacock::ExitReason::Signaled);
    CHECK(!peacock::parseExitCode("v1 0 DONE").has_value());
    CHECK(!peacock::parseExitCode("v9 0 EXITED").has_value());
    CHECK(!peacock::parseExitCode("v1 99999999999 EXITED").has_value());
    CHECK(!peacock::parseExitCode("v1 zero EXITED").has_value());
}

void testNothingWrittenIsNotStarted() {
    auto dir = freshAttempt("not_started");
    auto r = peacock::recoverAttempt(dir, noProcess());
    CHECK(r.outcome == RecoveryOutcome::NotStarted);
}

void testIdentityWithLiveMatchingProcessIsRunning() {
    auto dir = freshAttempt("running");
    writeFile(dir / "identity", "v1 4242 555\n");
    auto r = peacock::recoverAttempt(dir, liveProcess(555));
    CHECK(r.outcome == RecoveryOutcome::Running);
    CHECK(r.identity.has_value() && r.identity->pid == 4242);
}

void testIdentityWithMissingProcessIsNotConfirmed() {
    auto dir = freshAttempt("not_confirmed");
    writeFile(dir / "identity", "v1 4242 555\n");
    auto r = peacock::recoverAttempt(dir, noProcess());
    CHECK(r.outcome == RecoveryOutcome::NotConfirmed);
    CHECK(r.identity.has_value());
}

void testRecycledPidIsNotConfirmed() {
    // The pid is alive but with a different start time: it is another process.
    auto dir = freshAttempt("recycled_pid");
    writeFile(dir / "identity", "v1 4242 555\n");
    auto r = peacock::recoverAttempt(dir, liveProcess(999));
    CHECK(r.outcome == RecoveryOutcome::NotConfirmed);
}

void testExitCodeWinsOverRunningIdentity() {
    auto dir = freshAttempt("exit_wins");
    writeFile(dir / "identity", "v1 4242 555\n");
    writeFile(dir / "exitcode", "v1 0 EXITED\n");
    auto r = peacock::recoverAttempt(dir, liveProcess(555));
    CHECK(r.outcome == RecoveryOutcome::Terminated);
    CHECK(r.exit.has_value() && r.exit->exitCode == 0);
}

void testCorruptExitCodeIsCorruptEvenWithValidIdentity() {
    auto dir = freshAttempt("corrupt_exit");
    writeFile(dir / "identity", "v1 4242 555\n");
    writeFile(dir / "exitcode", "v1 garbage");
    auto r = peacock::recoverAttempt(dir, noProcess());
    CHECK(r.outcome == RecoveryOutcome::Corrupt);
    CHECK(!r.exit.has_value());
}

void testCorruptIdentityIsCorrupt() {
    auto dir = freshAttempt("corrupt_identity");
    writeFile(dir / "identity", "v7 4242 555");
    auto r = peacock::recoverAttempt(dir, liveProcess(555));
    CHECK(r.outcome == RecoveryOutcome::Corrupt);
    CHECK(!r.detail.empty());
}

void testStateNames() {
    CHECK(peacock::stateName(RecoveryOutcome::Running) == "RUNNING");
    CHECK(peacock::stateName(RecoveryOutcome::Terminated) == "TERMINATED");
    CHECK(peacock::stateName(RecoveryOutcome::NotConfirmed) == "NOT_CONFIRMED");
    CHECK(peacock::stateName(RecoveryOutcome::Corrupt) == "CORRUPT");
    CHECK(peacock::stateName(RecoveryOutcome::NotStarted).empty());
}

/**
 * @brief Returns the stored state of an attempt, or an empty string if it is not listed.
 */
std::string storedState(const peacock::RunRegistry& registry, const std::string& attemptId) {
    const auto runs = registry.list();
    if (!runs) {
        return "<error>";
    }
    for (const auto& run : *runs) {
        if (run.attemptId == attemptId) {
            return run.state;
        }
    }
    return "";
}

void testReconcileUpdatesEachAttemptFromItsWrapperFiles() {
    auto root = std::filesystem::temp_directory_path() / "peacock_attempt_recovery_tests" / "reconcile";
    std::filesystem::remove_all(root);
    peacock::RunRegistry registry(root, std::chrono::seconds(3600));

    // Every attempt starts as ACCEPTED, as if the agent had admitted it before a restart.
    for (const char* id : {"att-running", "att-done", "att-corrupt", "att-nothing", "att-final"}) {
        CHECK(registry.start(id).has_value());
    }
    writeFile(root / "att-running" / "identity", "v1 4242 555\n");
    writeFile(root / "att-done" / "identity", "v1 4243 555\n");
    writeFile(root / "att-done" / "exitcode", "v1 0 EXITED\n");
    writeFile(root / "att-corrupt" / "identity", "v9 4244 555");
    // att-nothing: ACCEPTED with no wrapper files. The launch was never confirmed, so it becomes START_FAIL
    // and gets the cancel marker: after a restart nothing would ever launch or resolve it otherwise.
    // att-final: already TERMINATED, and its identity still looks alive but there is no exitcode.
    CHECK(registry.setState("att-final", "TERMINATED").has_value());
    writeFile(root / "att-final" / "identity", "v1 4245 555\n");

    // A wrapper started but the agent died before recording a state: the lock has no state.
    std::filesystem::create_directories(root / "att-stateless");
    writeFile(root / "att-stateless" / "identity", "v1 4246 555\n");

    auto report = peacock::reconcileRuns(registry, liveProcess(555));
    CHECK(report.has_value());
    if (report) {
        CHECK(report->examined == 6);
        CHECK(report->updated == 5);  // running, done, corrupt, stateless, nothing
    }

    CHECK(storedState(registry, "att-running") == "RUNNING");
    CHECK(storedState(registry, "att-done") == "TERMINATED");
    CHECK(storedState(registry, "att-corrupt") == "CORRUPT");
    CHECK(storedState(registry, "att-nothing") == "START_FAIL");
    CHECK(std::filesystem::exists(root / "att-nothing" / "cancel_requested"));
    CHECK(storedState(registry, "att-final") == "TERMINATED");
    CHECK(storedState(registry, "att-stateless") == "RUNNING");
}

void testFailedStartIsNeverReportedRunning() {
    // A START_FAIL attempt whose wrapper starts late: the job is stopped, the state stays START_FAIL until the
    // exitcode is written, and then it becomes TERMINATED. RUNNING must never appear.
    auto root = std::filesystem::temp_directory_path() / "peacock_attempt_recovery_tests" / "late";
    std::filesystem::remove_all(root);
    peacock::RunRegistry registry(root, std::chrono::seconds(3600));
    CHECK(registry.start("late-1").has_value());
    CHECK(registry.setState("late-1", "START_FAIL").has_value());
    writeFile(root / "late-1" / "identity", "v1 4242 555\n");

    auto report = peacock::reconcileRuns(registry, liveProcess(555));
    CHECK(report.has_value());
    CHECK(storedState(registry, "late-1") == "START_FAIL");
    CHECK(std::filesystem::exists(root / "late-1" / "cancel_requested"));

    // The wrapper stops the job and writes exitcode: the attempt is then final.
    writeFile(root / "late-1" / "exitcode", "v1 -15 KILLED_BY_REQUEST\n");
    report = peacock::reconcileRuns(registry, liveProcess(555));
    CHECK(report.has_value());
    CHECK(storedState(registry, "late-1") == "TERMINATED");
}

void testRepeatedReconcileFollowsTheRunToItsEnd() {
    // The monitor calls reconcileRuns repeatedly: RUNNING must become TERMINATED once exitcode appears.
    auto root = std::filesystem::temp_directory_path() / "peacock_attempt_recovery_tests" / "follow";
    std::filesystem::remove_all(root);
    peacock::RunRegistry registry(root, std::chrono::seconds(3600));
    CHECK(registry.start("att-follow").has_value());
    writeFile(root / "att-follow" / "identity", "v1 4242 555\n");

    auto first = peacock::reconcileRuns(registry, liveProcess(555));
    CHECK(first.has_value() && first->updated == 1);
    CHECK(storedState(registry, "att-follow") == "RUNNING");

    auto idle = peacock::reconcileRuns(registry, liveProcess(555));
    CHECK(idle.has_value() && idle->updated == 0);  // nothing changed, nothing written

    writeFile(root / "att-follow" / "exitcode", "v1 0 EXITED\n");
    auto last = peacock::reconcileRuns(registry, liveProcess(555));
    CHECK(last.has_value() && last->updated == 1);
    CHECK(storedState(registry, "att-follow") == "TERMINATED");
}

void testReconcileTurnsDeadProcessIntoNotConfirmed() {
    auto root = std::filesystem::temp_directory_path() / "peacock_attempt_recovery_tests" / "reconcile_dead";
    std::filesystem::remove_all(root);
    peacock::RunRegistry registry(root, std::chrono::seconds(3600));
    CHECK(registry.start("att-lost").has_value());
    writeFile(root / "att-lost" / "identity", "v1 4242 555\n");

    auto report = peacock::reconcileRuns(registry, noProcess());
    CHECK(report.has_value() && report->updated == 1);
    CHECK(storedState(registry, "att-lost") == "NOT_CONFIRMED");
}

#ifdef __linux__
void testRealProbeSeesOwnProcessAsRunning() {
    auto dir = freshAttempt("real_self");
    const auto self = static_cast<std::int64_t>(::getpid());
    const auto start = peacock::linuxProcessStartTime(self);
    CHECK(start.has_value() && *start > 0);
    if (start) {
        writeFile(dir / "identity", "v1 " + std::to_string(self) + " " + std::to_string(*start));
        auto r = peacock::recoverAttempt(dir, peacock::linuxProcessStartTime);
        CHECK(r.outcome == RecoveryOutcome::Running);
    }
}

void testRealProbeSeesExitedChildAsNotConfirmed() {
    // Fork a child that exits at once, reap it, and keep its pid: it no longer exists.
    const pid_t child = ::fork();
    if (child == 0) {
        ::_exit(0);
    }
    int status = 0;
    ::waitpid(child, &status, 0);
    auto dir = freshAttempt("real_dead_child");
    writeFile(dir / "identity", "v1 " + std::to_string(child) + " 123");
    auto r = peacock::recoverAttempt(dir, peacock::linuxProcessStartTime);
    CHECK(r.outcome == RecoveryOutcome::NotConfirmed);
}

void testStartTimeParsingWithParenthesesInCommName() {
    // comm may contain ')' and spaces; the parser must read fields after the last ')'.
    const auto self = static_cast<std::int64_t>(::getpid());
    const auto before = peacock::linuxProcessStartTime(self);
    ::prctl(PR_SET_NAME, "a) b c", 0, 0, 0);
    const auto after = peacock::linuxProcessStartTime(self);
    CHECK(before.has_value() && after.has_value());
    if (before && after) {
        CHECK(*before == *after);  // renaming must not change the start time
    }
}
#endif

}  // namespace

int main() {
    testParseIdentity();
    testParseExitCode();
    testNothingWrittenIsNotStarted();
    testIdentityWithLiveMatchingProcessIsRunning();
    testIdentityWithMissingProcessIsNotConfirmed();
    testRecycledPidIsNotConfirmed();
    testExitCodeWinsOverRunningIdentity();
    testCorruptExitCodeIsCorruptEvenWithValidIdentity();
    testCorruptIdentityIsCorrupt();
    testStateNames();
    testReconcileUpdatesEachAttemptFromItsWrapperFiles();
    testFailedStartIsNeverReportedRunning();
    testRepeatedReconcileFollowsTheRunToItsEnd();
    testReconcileTurnsDeadProcessIntoNotConfirmed();
#ifdef __linux__
    testRealProbeSeesOwnProcessAsRunning();
    testRealProbeSeesExitedChildAsNotConfirmed();
    testStartTimeParsingWithParenthesesInCommName();
#endif

    std::printf("attempt_recovery: %d checks, %d failed\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
