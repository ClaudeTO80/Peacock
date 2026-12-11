/**
 * @file Scheduler.cpp
 * @brief Implementation of the queue selection in Scheduler.hpp.
 */
#include "Peacock/Scheduler.hpp"

#include <algorithm>
#include <utility>

namespace peacock {

namespace {

constexpr std::int64_t kMinMarginMb = 1024;
constexpr std::int64_t kMsPerMinute = 60'000;

/**
 * @brief Milliseconds a candidate has waited, never negative.
 */
std::int64_t waitedMs(const Candidate& candidate, std::int64_t nowMs) {
    return std::max<std::int64_t>(0, nowMs - candidate.submittedAtMs);
}

}  // namespace

std::int64_t memoryMarginMb(std::int64_t totalMb) {
    return std::max(totalMb / 10, kMinMarginMb);
}

double scoreOf(const Candidate& candidate, std::int64_t nowMs, const SchedulePolicy& policy) {
    const std::int64_t agingMs = std::max<std::int64_t>(1, policy.agingMinutesPerPoint) * kMsPerMinute;
    const double bonus = static_cast<double>(waitedMs(candidate, nowMs)) / static_cast<double>(agingMs);
    return static_cast<double>(candidate.priority) + bonus;
}

std::vector<std::string> selectDispatch(const std::vector<Candidate>& queued, const Capacity& capacity,
                                        std::int64_t nowMs, const SchedulePolicy& policy) {
    std::vector<std::string> selected;
    if (capacity.occupiedJobs >= capacity.maxJobs) {
        return selected;
    }
    const std::size_t slots = capacity.maxJobs - capacity.occupiedJobs;

    // Score is computed once per call, so the sort sees a consistent order.
    std::vector<std::pair<double, const Candidate*>> ordered;
    ordered.reserve(queued.size());
    for (const Candidate& candidate : queued) {
        ordered.emplace_back(scoreOf(candidate, nowMs, policy), &candidate);
    }
    std::sort(ordered.begin(), ordered.end(), [](const auto& a, const auto& b) {
        if (a.first != b.first) {
            return a.first > b.first;
        }
        if (a.second->submittedAtMs != b.second->submittedAtMs) {
            return a.second->submittedAtMs < b.second->submittedAtMs;
        }
        return a.second->attemptId < b.second->attemptId;
    });

    std::int64_t freeMb = capacity.freeMb;
    const std::int64_t reserveMs = std::max<std::int64_t>(0, policy.reserveAfterMinutes) * kMsPerMinute;
    for (const auto& [score, candidate] : ordered) {
        (void)score;
        if (selected.size() >= slots) {
            break;
        }
        if (candidate->ramMb <= freeMb) {
            selected.push_back(candidate->attemptId);
            freeMb -= candidate->ramMb;
            continue;
        }
        // Blocked: a long-waiting candidate holds the queue until resources free up.
        if (waitedMs(*candidate, nowMs) >= reserveMs) {
            break;
        }
    }
    return selected;
}

}  // namespace peacock
