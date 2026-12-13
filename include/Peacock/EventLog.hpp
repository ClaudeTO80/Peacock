/**
 * @file EventLog.hpp
 * @brief Persistent, append-only event log with sequence numbers and acknowledgements.
 *
 * An agent records every run-state transition here before sending it to the
 * dispatcher. An event is removed from the file only after the dispatcher has
 * acknowledged it, so an event is never lost across a crash or a network failure.
 */
#ifndef PEACOCK_EVENT_LOG_HPP
#define PEACOCK_EVENT_LOG_HPP

#include <cstdint>
#include <expected>
#include <filesystem>
#include <string>
#include <vector>

namespace peacock {

/**
 * @brief Error categories returned by EventLog operations.
 */
enum class EventLogErrorCode {
    IoError,        ///< The underlying file could not be read, written or renamed.
    CorruptRecord,  ///< A record in the file does not follow the expected format.
    UnknownSeq,     ///< The acknowledged sequence number is beyond the last appended one.
    InvalidPayload, ///< The payload contains a line break, which the one-record-per-line format cannot hold.
};

/**
 * @brief Error returned by EventLog operations.
 */
struct EventLogError {
    EventLogErrorCode code;  ///< Error category.
    std::string message;     ///< Human-readable detail.
};

/**
 * @brief One logged event.
 */
struct EventRecord {
    std::uint64_t seq{0};  ///< Monotonic sequence number, assigned on append.
    std::string payload;   ///< Opaque event body (for example a serialised JSON object).
};

/**
 * @brief File-backed event log.
 *
 * On disk each record is one line: `<seq>TAB<escaped payload>LF`. Backslash,
 * newline and carriage return inside a payload are escaped, so one record is
 * always one line. Acknowledgement compacts the file atomically (write to a
 * temporary file, then rename).
 *
 * @note Not thread-safe. The agent uses a single sender thread for this log.
 */
class EventLog {
public:
    /**
     * @brief Opens the log at @p path, creating it if it does not exist.
     * @param path File that stores the log.
     * @return The opened log, or an error if the file is unreadable or corrupt.
     */
    static std::expected<EventLog, EventLogError> open(const std::filesystem::path& path);

    /**
     * @brief Appends a payload and persists it before returning.
     * @param payload Event body. May contain any bytes.
     * @return The sequence number assigned to the event.
     */
    std::expected<std::uint64_t, EventLogError> append(const std::string& payload);

    /**
     * @brief Acknowledges every event up to and including @p seq and removes them from the file.
     * @param seq Highest sequence number confirmed by the dispatcher.
     * @return Success, or an error if @p seq was never appended or the file cannot be rewritten.
     */
    std::expected<void, EventLogError> ack(std::uint64_t seq);

    /**
     * @brief Returns the events that are still waiting for an acknowledgement, in sequence order.
     * @return Unacknowledged records.
     */
    [[nodiscard]] const std::vector<EventRecord>& pending() const noexcept;

    /**
     * @brief Returns the highest sequence number ever appended, or 0 if none.
     * @return Last assigned sequence number.
     */
    [[nodiscard]] std::uint64_t lastSeq() const noexcept;

    /**
     * @brief Returns the highest acknowledged sequence number, or 0 if none.
     * @return Last acknowledged sequence number.
     */
    [[nodiscard]] std::uint64_t ackedSeq() const noexcept;

private:
    EventLog(std::filesystem::path path, std::vector<EventRecord> records,
             std::uint64_t lastSeq, std::uint64_t ackedSeq);

    std::filesystem::path path_;
    std::vector<EventRecord> pending_;
    std::uint64_t lastSeq_{0};
    std::uint64_t ackedSeq_{0};
};

}  // namespace peacock

#endif  // PEACOCK_EVENT_LOG_HPP
