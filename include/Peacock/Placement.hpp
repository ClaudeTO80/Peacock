/**
 * @file Placement.hpp
 * @brief Choice of the machine that runs a job: eligibility, ranking, and whether a job can ever run.
 * @details Pure functions with no I/O, so the rules are tested without a network or a database. The dispatcher
 *          builds the capacities from the agents' answers to GET /capacity and calls these functions.
 */
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace peacock {

/**
 * @brief What the dispatcher knows about one agent: its last answer to GET /capacity, and whether it may be used.
 */
struct AgentCapacity {
    std::string agentId;                  ///< Identifier of the agent.
    std::string os;                       ///< Operating system reported by the agent, for example "linux".
    std::int64_t ramTotalMb = 0;          ///< Total memory of the machine.
    std::int64_t ramFreeMb = 0;           ///< Memory free after the margin and the jobs already on the agent.
    std::int64_t slotsFree = 0;           ///< Jobs the agent can still take.
    double cpuLoad = 0.0;                 ///< One-minute load average.
    std::vector<std::string> tags;        ///< Labels set by the operator on the agent.
    bool usable = false;                  ///< Reachable recently, and neither revoked nor declared dead.
};

/**
 * @brief What a queued run needs from a machine.
 */
struct Requirements {
    std::string os;                       ///< Required operating system; empty: any.
    std::vector<std::string> tags;        ///< Every tag must be present on the machine.
    std::int64_t ramMb = 0;               ///< Memory the job needs.
};

/**
 * @brief Whether the agent can take the job now: usable, right operating system and tags, a free slot, and enough
 *        free memory.
 */
bool fitsNow(const AgentCapacity& agent, const Requirements& requirements);

/**
 * @brief Whether some known agent could take the job at all, ignoring the current load: right operating system and
 *        tags, and enough total memory. A job that fails this is UNSATISFIABLE; one that only fails fitsNow waits
 *        with NO_CAPACITY.
 */
bool satisfiable(const std::vector<AgentCapacity>& agents, const Requirements& requirements);

/**
 * @brief The agents that can take the job now, best first.
 * @details Order: lower cpuLoad, then more ramFreeMb, then agentId, so the result is the same for the same input.
 */
std::vector<std::string> rankCandidates(const std::vector<AgentCapacity>& agents, const Requirements& requirements);

}  // namespace peacock
