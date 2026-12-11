/**
 * @file Scheduler.hpp
 * @brief Pure selection of the queued attempts to start next.
 *
 * The queue is not FIFO. Each queued attempt has a score:
 *
 *     score = priority + waitedMinutes / agingMinutesPerPoint
 *
 * so a waiting job gains one point every `agingMinutesPerPoint` minutes and cannot be
 * overtaken forever by newer, higher-priority work. Candidates are considered by
 * descending score, then by submission time, then by attempt identifier.
 *
 * Admission is by memory and by slots:
 *  - a candidate starts only if its `ramMb` fits in the memory still free;
 *  - a candidate that does not fit is skipped (backfill): smaller jobs behind it may start;
 *  - once a candidate that does not fit has waited at least `reserveAfterMinutes`, it holds a
 *    reservation: nothing behind it starts until it does. This bounds the wait of a large job
 *    that would otherwise be overtaken indefinitely by small ones.
 *
 * Free memory is `MemAvailable - margin - sum(ramMb of occupied attempts)`. Occupied attempts
 * count their full estimate even when the kernel already accounts part of it, so the estimate is
 * conservative. Everything here is a pure function of its inputs; the agent supplies the clock,
 * the memory reading and the attempt states.
 */
#ifndef PEACOCK_SCHEDULER_HPP
#define PEACOCK_SCHEDULER_HPP

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace peacock {

/// An attempt in state QUEUED, as seen by the scheduler.
struct Candidate {
    std::string attemptId;     ///< Identifier of the attempt.
    std::int64_t ramMb = 0;    ///< Memory estimate of the job, in MiB.
    std::int64_t priority = 0; ///< Base priority from the template.
    std::int64_t submittedAtMs = 0;  ///< Admission time, milliseconds since the Unix epoch.
};

/// Resources available when the selection is made.
struct Capacity {
    std::int64_t freeMb = 0;       ///< Memory free after the margin and the occupied attempts.
    std::size_t occupiedJobs = 0;  ///< Attempts that count against maxJobs (ACCEPTED, RUNNING, NOT_CONFIRMED).
    std::size_t maxJobs = 1;       ///< Concurrency limit of the agent.
};

/// Tuning of the selection.
struct SchedulePolicy {
    std::int64_t agingMinutesPerPoint = 10;  ///< Waiting minutes that add one point to the score.
    std::int64_t reserveAfterMinutes = 30;   ///< Wait after which a blocked candidate holds a reservation.
};

/**
 * @brief Memory kept free for the system: max(10% of total, 1024 MiB).
 * @param totalMb Total physical memory in MiB.
 * @return The margin in MiB.
 */
std::int64_t memoryMarginMb(std::int64_t totalMb);

/**
 * @brief Score of a candidate at @p nowMs. Higher is started earlier.
 * @param candidate The queued attempt.
 * @param nowMs Current time, milliseconds since the Unix epoch.
 * @param policy Aging rate.
 * @return priority plus the aging bonus; the bonus is never negative.
 */
double scoreOf(const Candidate& candidate, std::int64_t nowMs, const SchedulePolicy& policy);

/**
 * @brief Chooses which queued attempts start now, in the order they should start.
 * @param queued Attempts in state QUEUED. The order of the input does not matter.
 * @param capacity Resources available now.
 * @param nowMs Current time, milliseconds since the Unix epoch.
 * @param policy Aging and reservation tuning.
 * @return Identifiers of the attempts to start, possibly empty.
 */
std::vector<std::string> selectDispatch(const std::vector<Candidate>& queued, const Capacity& capacity,
                                        std::int64_t nowMs, const SchedulePolicy& policy);

}  // namespace peacock

#endif  // PEACOCK_SCHEDULER_HPP
