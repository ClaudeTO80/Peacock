/**
 * @file EventLog.hpp
 * @brief Persistent, append-only event log with sequence numbers and acknowledgements.
 *
 * @details
 * An agent records every run-state transition in an EventLog before sending it to the
 * dispatcher. An event is removed from the file only after the dispatcher has acknowledged
 * it, so an event is never lost across a crash or a network failure. Sequence numbers are
 * assigned on append and never reused, including across restarts.
 *
 * The on-disk format is documented in EventLog (see the class description). The design
 * rationale is in `docs/design-decisions.md`, section 3 (state and communication).
 *
 * @see peacock::EventLog
 * @see docs/design-decisions.md
 */
#ifndef PEACOCK_EVENT_LOG_HPP
#define PEACOCK_EVENT_LOG_HPP

#include <cstdint>
#include <expected>
#include <filesystem>
#include <string>
#include <vector>

/**
 * @namespace peacock
 * @brief Public API of the Peacock dispatcher and agent.
 */
namespace peacock {

/**
 * @brief Error categories returned by EventLog operations.
 *
 * @see EventLogError
 */
enum class EventLogErrorCode {
    IoError,        ///< The file could not be read, written, flushed or renamed.
    CorruptRecord,  ///< A line in the file does not follow the expected format.
    UnknownSeq,     ///< The acknowledged sequence number was never appended.
};

/**
 * @brief Error returned by EventLog operations.
 *
 * @details
 * The message is intended for humans and logs. Do not match on its text; use `code` instead.
 *
 * @see EventLogErrorCode
 */
struct EventLogError {
    EventLogErrorCode code;  ///< Error category.
    std::string message;     ///< Human-readable detail.
};

/**
 * @brief One logged event.
 *
 * @see EventLog::append
 * @see EventLog::pending
 */
struct EventRecord {
    std::uint64_t seq{0};  ///< Monotonic sequence number, assigned by EventLog::append.
    std::string payload;   ///< Opaque event body, for example a serialized JSON object.
};

/**
 * @brief File-backed, append-only event log with acknowledgements.
 *
 * @details
 * ### On-disk format
 * The file is a sequence of LF-terminated lines:
 * - An optional state line, always first after a compaction: `#state <lastSeq> <ackedSeq>`.
 * - Record lines: `<seq>` TAB `<escaped payload>`.
 *
 * In a payload, backslash, LF and CR are escaped as `\\`, `\n` and `\r`, so one record is
 * always exactly one line.
 *
 * ### Durability
 * - `append()` writes and flushes the record before returning.
 * - `ack()` rewrites the file atomically: the new content goes to `<path>.tmp`, which is then
 *   renamed over `<path>`. A crash leaves either the old or the new file, never a mix.
 *
 * ### Sequence numbers
 * The state line keeps the highest assigned sequence number even after every record has been
 * acknowledged, so numbering continues after a restart.
 *
 * @par Thread safety
 * Not thread-safe. The agent uses a single sender thread for each log.
 *
 * @par Example
 * @code
 * auto log = peacock::EventLog::open("agent-events.log");
 * if (!log) { return; }
 * auto seq = log->append(R"({"run":"42","state":"ACTIVE"})");
 * if (seq) {
 *     // ... after the dispatcher acknowledges the event:
 *     (void)log->ack(*seq);
 * }
 * @endcode
 *
 * @see EventRecord
 * @see EventLogError
 * @see docs/design-decisions.md (section 3, "State and communication")
 */
class EventLog {
public:
    /**
     * @brief Opens the log at @p path, creating it if it does not exist.
     *
     * @details
     * Reads every record, drops the ones at or below the acknowledged sequence number, and
     * recovers the last assigned sequence number. A missing file is an empty log.
     *
     * @param path File that stores the log.
     * @return The opened log, or an EventLogError with code IoError or CorruptRecord.
     */
    static std::expected<EventLog, EventLogError> open(const std::filesystem::path& path);

    /**
     * @brief Appends a payload and persists it before returning.
     *
     * @details
     * The sequence number is `lastSeq() + 1`. The record is written to the file and flushed
     * before the function returns, so a returned sequence number is durable.
     *
     * @param payload Event body. May contain any bytes; it is escaped on disk.
     * @return The sequence number assigned to the event, or an EventLogError with code IoError.
     */
    std::expected<std::uint64_t, EventLogError> append(const std::string& payload);

    /**
     * @brief Acknowledges every event up to and including @p seq and removes them from the file.
     *
     * @details
     * Acknowledging a sequence number that is already acknowledged is a no-op. The file is
     * rewritten atomically (see the class description). Events above @p seq stay pending.
     *
     * @param seq Highest sequence number confirmed by the dispatcher.
     * @return Success; EventLogError with code UnknownSeq if @p seq is greater than
     *         lastSeq(), or IoError if the file cannot be rewritten (the in-memory state is
     *         then left unchanged).
     */
    std::expected<void, EventLogError> ack(std::uint64_t seq);

    /**
     * @brief Returns the events still waiting for an acknowledgement.
     *
     * @return A reference, valid until the next call to append() or ack(), to the unacknowledged
     *         records in increasing sequence order.
     */
    [[nodiscard]] const std::vector<EventRecord>& pending() const noexcept;

    /**
     * @brief Returns the highest sequence number ever appended, or 0 if none.
     *
     * @return The last assigned sequence number.
     */
    [[nodiscard]] std::uint64_t lastSeq() const noexcept;

    /**
     * @brief Returns the highest acknowledged sequence number, or 0 if none.
     *
     * @return The last acknowledged sequence number. Always less than or equal to lastSeq().
     */
    [[nodiscard]] std::uint64_t ackedSeq() const noexcept;

private:
    /**
     * @brief Constructs a log from state recovered by open().
     *
     * @param path File backing the log.
     * @param records Unacknowledged records, in sequence order.
     * @param lastSeq Highest sequence number ever assigned.
     * @param ackedSeq Highest acknowledged sequence number.
     */
    EventLog(std::filesystem::path path, std::vector<EventRecord> records,
             std::uint64_t lastSeq, std::uint64_t ackedSeq);

    std::filesystem::path path_;               ///< File backing the log.
    std::vector<EventRecord> pending_;         ///< Unacknowledged records, in sequence order.
    std::uint64_t lastSeq_{0};                 ///< Highest assigned sequence number.
    std::uint64_t ackedSeq_{0};                ///< Highest acknowledged sequence number.
};

}  // namespace peacock

#endif  // PEACOCK_EVENT_LOG_HPP
