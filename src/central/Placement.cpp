/**
 * @file Placement.cpp
 * @brief Implementation of the placement rules.
 */
#include "Peacock/Placement.hpp"

#include <algorithm>

namespace peacock {
namespace {

/**
 * @brief Whether the agent has the operating system and every tag the job asks for.
 */
bool matchesStatic(const AgentCapacity& agent, const Requirements& requirements) {
    if (!requirements.os.empty() && agent.os != requirements.os) {
        return false;
    }
    return std::all_of(requirements.tags.begin(), requirements.tags.end(), [&agent](const std::string& tag) {
        return std::find(agent.tags.begin(), agent.tags.end(), tag) != agent.tags.end();
    });
}

}  // namespace

bool fitsNow(const AgentCapacity& agent, const Requirements& requirements) {
    return agent.usable && matchesStatic(agent, requirements) && agent.slotsFree > 0 &&
           agent.ramFreeMb >= requirements.ramMb;
}

bool satisfiable(const std::vector<AgentCapacity>& agents, const Requirements& requirements) {
    return std::any_of(agents.begin(), agents.end(), [&requirements](const AgentCapacity& agent) {
        return matchesStatic(agent, requirements) && agent.ramTotalMb >= requirements.ramMb;
    });
}

std::vector<std::string> rankCandidates(const std::vector<AgentCapacity>& agents, const Requirements& requirements) {
    std::vector<const AgentCapacity*> eligible;
    for (const AgentCapacity& agent : agents) {
        if (fitsNow(agent, requirements)) {
            eligible.push_back(&agent);
        }
    }
    std::sort(eligible.begin(), eligible.end(), [](const AgentCapacity* a, const AgentCapacity* b) {
        if (a->cpuLoad != b->cpuLoad) {
            return a->cpuLoad < b->cpuLoad;
        }
        if (a->ramFreeMb != b->ramFreeMb) {
            return a->ramFreeMb > b->ramFreeMb;
        }
        return a->agentId < b->agentId;
    });
    std::vector<std::string> out;
    out.reserve(eligible.size());
    for (const AgentCapacity* agent : eligible) {
        out.push_back(agent->agentId);
    }
    return out;
}

}  // namespace peacock
