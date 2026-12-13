/**
 * @file EventJournal.hpp
 * @brief Receiving side of the event stream: accepts each agent's events once, in sequence order.
 *
 * The dispatcher keeps one journal per agent. An event is accepted only when its sequence number is the
 * next one expected, so a resent event is recognised as a duplicate and a skipped one is reported as a
 * gap. The journal is written and synchronised before an acknowledgement is sent.
 */
#ifndef PEACOCK_EVENT_JOURNAL_HPP
#define PEACOCK_EVENT_JOURNAL_HPP

#include "Peacock/EventLog.hpp"

#include <cstdint>
#include <expected>
#include <filesystem>
#include <string>
#include <string_view>

namespace peacock {

/**
 * @brief Checks that an agent identifier is safe to use as a file name.
 * @param agentId Candidate identifier.
 * @return true if the identifier has 1 to 64 characters from `[A-Za-z0-9_-]`.
 */
bool isValidAgentId(std::string_view agentId);

/**
 * @brief Returns a new random identifier: 16 hexadecimal characters.
 * @details Used for the epoch of a receiver and for the stream of an agent. Two calls never repeat in practice.
 */
std::string newIdentifier();

/**
 * @brief What the journal did with an offered event.
 */
enum class JournalOutcome {
    Accepted,   ///< The event was the next expected one and is now stored.
    Duplicate,  ///< The event was already stored; nothing was written.
    Gap,        ///< The event is beyond the next expected one; nothing was written.
};

/**
 * @brief File-backed, append-only journal of accepted events for one agent.
 *
 * On disk each record is one line `<seq>TAB<payload>LF`, the same layout as EventLog, with the payload
 * stored verbatim. A journal that starts after a snapshot begins with the line `#base B`: the first record
 * then has sequence number B + 1. A last line without its line feed is an interrupted write: it was never acknowledged,
 * so open() discards it and the agent sends the event again.
 *
 * @note Not thread-safe. The dispatcher serialises the calls for each journal.
 */
class EventJournal {
public:
    /**
     * @brief Opens the journal at @p path, creating it if it does not exist.
     * @param path File that stores the journal.
     * @return The opened journal, or an error if the file is unreadable or inconsistent.
     */
    static std::expected<EventJournal, EventLogError> open(const std::filesystem::path& path);

    /**
     * @brief Stores an event if it is the next expected one.
     * @param seq Sequence number assigned by the agent.
     * @param payload One-line event body.
     * @return The outcome, or an error if the payload is not one line or the file cannot be written.
     */
    std::expected<JournalOutcome, EventLogError> accept(std::uint64_t seq, const std::string& payload);

    /**
     * @brief Discards the stored events and starts the journal after @p base.
     * @details Used when the dispatcher receives a snapshot of the agent: the snapshot covers every event up
     *          to @p base, so the journal restarts at base + 1. The file is replaced atomically.
     * @param base Last sequence number covered by the snapshot.
     * @return Nothing, or an I/O error; on error the journal keeps its previous state.
     */
    std::expected<void, EventLogError> rebase(std::uint64_t base);

    /**
     * @brief Highest sequence number stored so far, which is the acknowledgement to send.
     * @return Last accepted sequence number, or 0 if none.
     */
    [[nodiscard]] std::uint64_t watermark() const noexcept;

private:
    EventJournal(std::filesystem::path path, std::uint64_t watermark);

    std::filesystem::path path_;
    std::uint64_t watermark_{0};
};

}  // namespace peacock

#endif  // PEACOCK_EVENT_JOURNAL_HPP
