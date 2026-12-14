/**
 * @file placement_test.cpp
 * @brief Unit tests of the placement rules: eligibility, ranking and satisfiability. No network, no database.
 */
#include "Peacock/Placement.hpp"

#include <cstdio>
#include <string>
#include <vector>

namespace {

int checks = 0;
int failures = 0;

void check(bool ok, const char* what) {
    ++checks;
    if (!ok) {
        ++failures;
        std::fprintf(stderr, "FAIL: %s\n", what);
    }
}

/// An agent that is usable, on linux, with 4 GiB free, two free slots and no tags, unless changed by the caller.
peacock::AgentCapacity agent(const std::string& id, double load = 0.5, std::int64_t freeMb = 4096) {
    peacock::AgentCapacity a;
    a.agentId = id;
    a.os = "linux";
    a.ramTotalMb = 8192;
    a.ramFreeMb = freeMb;
    a.slotsFree = 2;
    a.cpuLoad = load;
    a.usable = true;
    return a;
}

peacock::Requirements need(std::int64_t ramMb, const std::string& os = "", std::vector<std::string> tags = {}) {
    peacock::Requirements r;
    r.ramMb = ramMb;
    r.os = os;
    r.tags = std::move(tags);
    return r;
}

}  // namespace

int main() {
    // Eligibility of one agent.
    {
        peacock::AgentCapacity a = agent("a");
        check(peacock::fitsNow(a, need(1024)), "a usable agent with room fits");
        a.usable = false;
        check(!peacock::fitsNow(a, need(1024)), "an unusable agent never fits");
        a = agent("a");
        check(!peacock::fitsNow(a, need(8192)), "a job above the free memory does not fit now");
        a.slotsFree = 0;
        check(!peacock::fitsNow(a, need(1024)), "no free slot: does not fit");
        a = agent("a");
        check(!peacock::fitsNow(a, need(1024, "windows")), "wrong operating system does not fit");
        a.tags = {"gpu"};
        check(peacock::fitsNow(a, need(1024, "linux", {"gpu"})), "tag present: fits");
        check(!peacock::fitsNow(a, need(1024, "", {"gpu", "fast-disk"})), "missing tag: does not fit");
    }

    // Ranking: lower load first, then more free memory, then identifier.
    {
        const std::vector<peacock::AgentCapacity> fleet = {agent("c", 0.9, 4096), agent("a", 0.2, 2048),
                                                            agent("b", 0.2, 6144)};
        const auto order = peacock::rankCandidates(fleet, need(1024));
        check(order == std::vector<std::string>({"b", "a", "c"}),
              "rank: lowest load first, then more free memory");

        const std::vector<peacock::AgentCapacity> ties = {agent("z", 0.5, 4096), agent("m", 0.5, 4096)};
        check(peacock::rankCandidates(ties, need(1024)) == std::vector<std::string>({"m", "z"}),
              "rank: equal load and memory are ordered by agentId");

        peacock::AgentCapacity down = agent("down", 0.0, 8000);
        down.usable = false;
        const std::vector<peacock::AgentCapacity> mixed = {down, agent("up", 0.9, 4096)};
        check(peacock::rankCandidates(mixed, need(1024)) == std::vector<std::string>({"up"}),
              "rank: an unusable agent is never a candidate, even with more memory");
        check(peacock::rankCandidates(mixed, need(8000)).empty(), "rank: nothing fits a job above every free memory");
    }

    // Satisfiability: a job no known agent could ever take is UNSATISFIABLE, not NO_CAPACITY.
    {
        const std::vector<peacock::AgentCapacity> fleet = {agent("a", 0.5, 100)};
        check(peacock::satisfiable(fleet, need(2000)), "a job below the total memory is satisfiable, even if now full");
        check(!peacock::satisfiable(fleet, need(16000)), "a job above every total memory is unsatisfiable");
        check(!peacock::satisfiable(fleet, need(1000, "windows")), "no agent with the operating system: unsatisfiable");
        check(!peacock::satisfiable(fleet, need(1000, "", {"gpu"})), "no agent with the tag: unsatisfiable");
        check(!peacock::satisfiable({}, need(1)), "an empty fleet satisfies nothing");
        peacock::AgentCapacity dead = agent("dead");
        dead.usable = false;
        check(peacock::satisfiable({dead}, need(1000)), "satisfiability ignores usability: a dead machine can return");
    }

    std::printf("placement: %d checks, %d failed\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
