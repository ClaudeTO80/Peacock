/**
 * @file run_store_test.cpp
 * @brief Unit tests for peacock::RunStore: submission, queue order, attempts and the transition rules.
 * Uses a minimal harness and a temporary database.
 */
#include "Peacock/RunStore.hpp"

#include <cstdio>
#include <filesystem>
#include <string>

namespace {

int g_failures = 0;
int g_checks = 0;

#define CHECK(cond)                                                                      \
    do {                                                                                 \
        ++g_checks;                                                                      \
        if (!(cond)) {                                                                   \
            ++g_failures;                                                                \
            std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); \
        }                                                                                \
    } while (0)

peacock::JobSpec job(const std::string& command, std::int64_t ram, std::int64_t priority = 0) {
    peacock::JobSpec spec;
    spec.command = command;
    spec.ramMb = ram;
    spec.priority = priority;
    return spec;
}

std::string stateOf(peacock::RunStore& store, const std::string& runId) {
    const auto run = store.run(runId);
    return run && run->has_value() ? (*run)->state : std::string("?");
}

}  // namespace

int main() {
    const auto dir = std::filesystem::temp_directory_path() / "peacock_run_store_test";
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    const auto opened = peacock::RunStore::open(dir / "runs.db");
    CHECK(opened.has_value());
    if (!opened) {
        std::fprintf(stderr, "open: %s\n", opened.error().c_str());
        return 1;
    }
    peacock::RunStore& store = **opened;

    // Submission: the same submission id and job gives the same run; a different job is a conflict.
    const auto first = store.submit("sub-1", job("/bin/sleep", 100), 1000);
    CHECK(first.has_value() && first->created && !first->conflict);
    const std::string runA = first ? first->runId : "";
    const auto again = store.submit("sub-1", job("/bin/sleep", 100), 2000);
    CHECK(again.has_value() && !again->created && again->runId == runA);
    const auto conflict = store.submit("sub-1", job("/bin/true", 100), 3000);
    CHECK(conflict.has_value() && conflict->conflict && conflict->runId.empty());
    CHECK(!store.submit("bad id!", job("/bin/true", 1), 1).has_value());

    // Queue order: priority first, then the oldest.
    const auto low = store.submit("sub-low", job("/bin/true", 10, 0), 1100);
    const auto high = store.submit("sub-high", job("/bin/true", 10, 5), 1200);
    CHECK(low.has_value() && high.has_value());
    const auto queue = store.queued();
    CHECK(queue.has_value() && queue->size() == 3);
    if (queue && queue->size() == 3) {
        CHECK((*queue)[0].runId == high->runId);
        CHECK((*queue)[1].runId == runA);
        CHECK((*queue)[2].runId == low->runId);
    }

    // Beginning an attempt moves the run out of the queue and numbers the attempt.
    const auto attempt1 = store.beginAttempt(runA, "node-a", 4000);
    CHECK(attempt1.has_value() && attempt1->attemptId == runA + "-a1" && attempt1->number == 1);
    CHECK(stateOf(store, runA) == "DISPATCHED");
    CHECK(!store.beginAttempt(runA, "node-a", 4001).has_value());  // not queued any more

    // The agent refuses for lack of capacity: the attempt is closed as REFUSED and the run is queued again.
    CHECK(store.closeAttempt(attempt1->attemptId, "REFUSED", "QUEUED", "NO_CAPACITY").has_value());
    CHECK(stateOf(store, runA) == "QUEUED");
    const auto attempt2 = store.beginAttempt(runA, "node-a", 5000);
    CHECK(attempt2.has_value() && attempt2->attemptId == runA + "-a2");

    // Events from another agent, or for an unknown attempt, change nothing.
    CHECK(store.applyAgentState("node-b", attempt2->attemptId, "RUNNING", 3).has_value());
    CHECK(store.attempt(attempt2->attemptId).value()->state == "DISPATCHED");
    CHECK(store.applyAgentState("node-a", "no-such-attempt", "RUNNING", 3).has_value());

    // An accepted attempt is confirmed, and RUNNING keeps the run dispatched.
    CHECK(store.applyAgentState("node-a", attempt2->attemptId, "RUNNING", 3).has_value());
    CHECK(store.attempt(attempt2->attemptId).value()->confirmed);
    CHECK(stateOf(store, runA) == "DISPATCHED");

    // TERMINATED is final for both the attempt and the run; a later event does not move it.
    CHECK(store.applyAgentState("node-a", attempt2->attemptId, "TERMINATED", 3).has_value());
    CHECK(stateOf(store, runA) == "TERMINATED");
    CHECK(store.applyAgentState("node-a", attempt2->attemptId, "RUNNING", 3).has_value());
    CHECK(store.attempt(attempt2->attemptId).value()->state == "TERMINATED");

    // Start failures: queued again up to the limit, then INFRA.
    const auto b1 = store.beginAttempt(low->runId, "node-a", 6000);
    CHECK(b1.has_value());
    CHECK(store.applyAgentState("node-a", b1->attemptId, "START_FAIL", 2).has_value());
    CHECK(stateOf(store, low->runId) == "QUEUED");
    const auto b2 = store.beginAttempt(low->runId, "node-a", 7000);
    CHECK(b2.has_value());
    CHECK(store.applyAgentState("node-a", b2->attemptId, "START_FAIL", 2).has_value());
    CHECK(stateOf(store, low->runId) == "INFRA");

    // Cancel: a queued run is cancelled at once; a dispatched run is recorded and its attempt is listed.
    const auto cancelled = store.submit("sub-cancel", job("/bin/true", 10), 8000);
    CHECK(cancelled.has_value());
    const auto queuedCancel = store.requestCancel(cancelled->runId);
    CHECK(queuedCancel.has_value() && *queuedCancel == "CANCELLED");
    CHECK(!store.requestCancel(cancelled->runId).has_value());  // already final
    const auto running = store.submit("sub-run", job("/bin/sleep", 10), 9000);
    CHECK(running.has_value());
    CHECK(store.beginAttempt(running->runId, "node-a", 9500).has_value());
    const auto dispatchedCancel = store.requestCancel(running->runId);
    CHECK(dispatchedCancel.has_value() && *dispatchedCancel == "DISPATCHED");
    const auto toCancel = store.attemptsToCancel();
    CHECK(toCancel.has_value() && toCancel->size() == 1 && (*toCancel)[0].runId == running->runId);
    // The agent reports the job as killed: the run is cancelled, not terminated.
    const auto killedAttempt = (*toCancel)[0].attemptId;
    CHECK(store.applyAgentState("node-a", killedAttempt, "TERMINATED", 3).has_value());
    CHECK(stateOf(store, running->runId) == "CANCELLED");
    CHECK(store.attemptsToCancel()->empty());

    // Unconfirmed attempts are the ones the scheduler must send again.
    const auto pending = store.submit("sub-pending", job("/bin/true", 10), 10000);
    CHECK(pending.has_value());
    CHECK(store.beginAttempt(pending->runId, "node-a", 10100).has_value());
    const auto unconfirmed = store.unconfirmed();
    CHECK(unconfirmed.has_value() && unconfirmed->size() == 1);
    if (unconfirmed && unconfirmed->size() == 1) {
        CHECK(store.confirm((*unconfirmed)[0].attemptId).has_value());
    }
    CHECK(store.unconfirmed()->empty());

    std::filesystem::remove_all(dir);
    std::printf("run_store: %d checks, %d failed\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
