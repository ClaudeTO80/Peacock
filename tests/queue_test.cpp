/**
 * @file queue_test.cpp
 * @brief Unit tests for the queue: selection (Scheduler), memory figures (SystemMemory) and the
 *        persisted attempt spec (AttemptSpec). Uses a minimal harness.
 */
#include "Peacock/AttemptSpec.hpp"
#include "Peacock/Scheduler.hpp"
#include "Peacock/SystemMemory.hpp"

#include <cstdio>
#include <string>
#include <vector>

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

constexpr std::int64_t kNow = 3'600'000LL * 10;  ///< Arbitrary clock; 10 hours after the epoch.

peacock::Candidate cand(const char* id, std::int64_t ramMb, std::int64_t priority, std::int64_t waitedMinutes) {
    return peacock::Candidate{id, ramMb, priority, kNow - waitedMinutes * 60'000};
}

peacock::Capacity capacity(std::int64_t freeMb, std::size_t occupied, std::size_t maxJobs) {
    peacock::Capacity c;
    c.freeMb = freeMb;
    c.occupiedJobs = occupied;
    c.maxJobs = maxJobs;
    return c;
}

std::vector<std::string> select(const std::vector<peacock::Candidate>& queued, const peacock::Capacity& c,
                                peacock::SchedulePolicy policy = {}) {
    return peacock::selectDispatch(queued, c, kNow, policy);
}

void testMemoryMargin() {
    CHECK(peacock::memoryMarginMb(8192) == 1024);   // 10% is below the floor
    CHECK(peacock::memoryMarginMb(32768) == 3276);  // 10% is above the floor
}

void testMemoryParsing() {
    const std::string text = "MemTotal:       16384000 kB\nMemFree:  100 kB\nMemAvailable:    8192000 kB\n";
    const auto info = peacock::parseMemoryInfo(text);
    CHECK(info.has_value());
    if (info) {
        CHECK(info->totalMb == 16000);
        CHECK(info->availableMb == 8000);
    }
    CHECK(!peacock::parseMemoryInfo("MemTotal: 1 kB\n").has_value());            // MemAvailable missing
    CHECK(!peacock::parseMemoryInfo("MemTotal: x kB\nMemAvailable: 1 kB\n").has_value());  // malformed
    CHECK(!peacock::parseMemoryInfo("MemTotal: 1 MB\nMemAvailable: 1 kB\n").has_value());   // wrong unit
}

void testPriorityOrder() {
    const auto order = select({cand("low", 100, 0, 0), cand("high", 100, 5, 0)}, capacity(10000, 0, 2));
    CHECK(order.size() == 2);
    if (order.size() == 2) {
        CHECK(order[0] == "high");
        CHECK(order[1] == "low");
    }
}

void testFifoWithinEqualScore() {
    peacock::Candidate later{"later", 100, 0, kNow - 1'000};
    peacock::Candidate earlier{"earlier", 100, 0, kNow - 5'000};
    const auto order = select({later, earlier}, capacity(10000, 0, 2));
    CHECK(order.size() == 2);
    if (order.size() == 2) {
        CHECK(order[0] == "earlier");
    }
}

void testSlotLimit() {
    CHECK(select({cand("a", 100, 0, 0), cand("b", 100, 0, 0)}, capacity(10000, 1, 2)).size() == 1);
    CHECK(select({cand("a", 100, 0, 0)}, capacity(10000, 2, 2)).empty());
    CHECK(select({}, capacity(10000, 0, 2)).empty());
}

void testBackfill() {
    // The big job does not fit and has not waited long enough to hold a reservation: the small one starts.
    const auto order = select({cand("big", 4000, 0, 1), cand("small", 500, 0, 0)}, capacity(1000, 0, 4));
    CHECK(order.size() == 1);
    if (order.size() == 1) {
        CHECK(order[0] == "small");
    }
}

void testReservation() {
    // The big job has waited past the reservation point: nothing behind it may start.
    const auto order = select({cand("big", 4000, 0, 45), cand("small", 500, 0, 0)}, capacity(1000, 0, 4));
    CHECK(order.empty());
}

void testReservationReleasedWhenFits() {
    // Once the reserved job fits, it starts, and the rest follow in order.
    const auto order = select({cand("big", 4000, 0, 45), cand("small", 500, 0, 0)}, capacity(5000, 0, 4));
    CHECK(order.size() == 2);
    if (order.size() == 2) {
        CHECK(order[0] == "big");
        CHECK(order[1] == "small");
    }
}

void testAgingOvertakesPriority() {
    // Waiting 60 minutes at 10 minutes per point gives 6 points, more than a priority of 5 with no wait.
    const auto order = select({cand("new", 100, 5, 0), cand("old", 100, 0, 60)}, capacity(10000, 0, 1));
    CHECK(order.size() == 1);
    if (order.size() == 1) {
        CHECK(order[0] == "old");
    }
}

void testMemoryAccounting() {
    // Free memory is shared: after the first job takes 600 MiB, the second (500 MiB) no longer fits.
    const auto order = select({cand("a", 600, 0, 0), cand("b", 500, 0, 0)}, capacity(1000, 0, 4));
    CHECK(order.size() == 1);
    if (order.size() == 1) {
        CHECK(order[0] == "a");
    }
}

void testScoreNeverNegativeBonus() {
    // A candidate whose submission time is in the future gets no bonus.
    peacock::Candidate future{"future", 100, 2, kNow + 60'000};
    CHECK(peacock::scoreOf(future, kNow, {}) == 2.0);
}

void testAttemptSpecRoundTrip() {
    peacock::AttemptSpec spec;
    spec.job.command = "/usr/bin/solver";
    spec.job.args = {"--name", "a \"quoted\" arg", "--path", "C:\\tmp"};
    spec.job.workdir = "/tmp/work";
    spec.job.ramMb = 2048;
    spec.job.priority = -3;
    spec.submittedAtMs = 1234567890123LL;

    const auto parsed = peacock::parseAttemptSpec(peacock::serializeAttemptSpec(spec));
    CHECK(parsed.has_value());
    if (parsed) {
        CHECK(parsed->job.command == spec.job.command);
        CHECK(parsed->job.args == spec.job.args);
        CHECK(parsed->job.workdir == spec.job.workdir);
        CHECK(parsed->job.ramMb == 2048);
        CHECK(parsed->job.priority == -3);
        CHECK(parsed->submittedAtMs == spec.submittedAtMs);
    }
    CHECK(!peacock::parseAttemptSpec("not json").has_value());
    CHECK(!peacock::parseAttemptSpec(R"({"command":"/bin/true"})").has_value());
    CHECK(!peacock::parseAttemptSpec(R"([])").has_value());
}

}  // namespace

int main() {
    testMemoryMargin();
    testMemoryParsing();
    testPriorityOrder();
    testFifoWithinEqualScore();
    testSlotLimit();
    testBackfill();
    testReservation();
    testReservationReleasedWhenFits();
    testAgingOvertakesPriority();
    testMemoryAccounting();
    testScoreNeverNegativeBonus();
    testAttemptSpecRoundTrip();
    std::printf("queue: %d checks, %d failed\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
