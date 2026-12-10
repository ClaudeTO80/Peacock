/**
 * @file attempt_recovery_test.cpp
 * @brief Unit tests for peacock::recoverAttempt and its parsers. Uses a minimal harness.
 */
#include "Peacock/AttemptRecovery.hpp"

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
#ifdef __linux__
    testRealProbeSeesOwnProcessAsRunning();
    testRealProbeSeesExitedChildAsNotConfirmed();
    testStartTimeParsingWithParenthesesInCommName();
#endif

    std::printf("attempt_recovery: %d checks, %d failed\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
