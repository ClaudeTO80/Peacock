/**
 * @file EventLog.cpp
 * @brief Implementation of peacock::EventLog.
 *
 * @details
 * The file format, durability rules and sequence-number guarantees are described in the
 * class documentation of peacock::EventLog (see `include/Peacock/EventLog.hpp`).
 *
 * @see include/Peacock/EventLog.hpp
 */
#include "Peacock/EventLog.hpp"

#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#endif

#include <charconv>
#include <cstdio>
#include <fstream>
#include <string_view>
#include <system_error>
#include <utility>

namespace peacock {

namespace {

/// Prefix of the state line written at the top of the file by rewrite().
constexpr std::string_view kStatePrefix = "#state ";

/**
 * @brief Escapes a payload so that it fits on one line.
 *
 * @details
 * Backslash becomes `\\`, LF becomes `\n` and CR becomes `\r`. Every other byte is copied
 * unchanged. The result is reversed by unescape().
 *
 * @param in Raw payload.
 * @return The escaped payload, containing no LF or CR bytes.
 *
 * @see unescape
 */
std::string escape(const std::string& in) {
    std::string out;
    out.reserve(in.size());
    for (const char c : in) {
        switch (c) {
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            default:   out += c; break;
        }
    }
    return out;
}

/**
 * @brief Reverses escape().
 *
 * @details
 * Rejects a dangling backslash at the end of the input and any escape sequence other than
 * `\\`, `\n` or `\r`.
 *
 * @param in Escaped payload, as read from one line of the file.
 * @return The raw payload, or an EventLogError with code CorruptRecord.
 *
 * @see escape
 */
std::expected<std::string, EventLogError> unescape(const std::string& in) {
    std::string out;
    out.reserve(in.size());
    for (std::size_t i = 0; i < in.size(); ++i) {
        if (in[i] != '\\') {
            out += in[i];
            continue;
        }
        if (++i >= in.size()) {
            return std::unexpected(EventLogError{EventLogErrorCode::CorruptRecord, "dangling escape"});
        }
        switch (in[i]) {
            case '\\': out += '\\'; break;
            case 'n':  out += '\n'; break;
            case 'r':  out += '\r'; break;
            default:
                return std::unexpected(EventLogError{EventLogErrorCode::CorruptRecord, "unknown escape"});
        }
    }
    return out;
}

/**
 * @brief Parses an unsigned 64-bit decimal integer that spans the whole input.
 *
 * @details
 * Uses std::from_chars, so no locale or leading sign is accepted. Trailing characters make
 * the parse fail.
 *
 * @param text Text to parse.
 * @return The value, or an EventLogError with code CorruptRecord.
 *
 * @see https://en.cppreference.com/w/cpp/utility/from_chars
 */
std::expected<std::uint64_t, EventLogError> parseU64(std::string_view text) {
    std::uint64_t value = 0;
    const auto* end = text.data() + text.size();
    const auto [ptr, ec] = std::from_chars(text.data(), end, value);
    if (ec != std::errc{} || ptr != end) {
        return std::unexpected(EventLogError{EventLogErrorCode::CorruptRecord, "bad number"});
    }
    return value;
}

/**
 * @brief Atomically replaces the log file with a state line and the given records.
 *
 * @details
 * Writes the new content to `<path>.tmp`, closes it, then renames it over @p path.
 * `std::filesystem::rename` replaces the destination atomically on POSIX file systems, so a
 * crash leaves either the previous or the new file. On Windows, MoveFileExW with
 * MOVEFILE_WRITE_THROUGH is used instead (UNVERIFIED on Windows, see TODO.md).
 *
 * @param path Destination file.
 * @param lastSeq Highest sequence number ever assigned, written to the state line.
 * @param ackedSeq Highest acknowledged sequence number, written to the state line.
 * @param records Records to keep, in sequence order.
 * @return Success, or an EventLogError with code IoError.
 *
 * @see https://en.cppreference.com/w/cpp/filesystem/rename
 */
std::expected<void, EventLogError> rewrite(const std::filesystem::path& path, std::uint64_t lastSeq,
                                           std::uint64_t ackedSeq,
                                           const std::vector<EventRecord>& records) {
    auto tmp = path;
    tmp += ".tmp";
    {
        std::ofstream out(tmp, std::ios::trunc | std::ios::binary);
        if (!out) {
            return std::unexpected(EventLogError{EventLogErrorCode::IoError, "cannot open temporary file"});
        }
        out << kStatePrefix << lastSeq << ' ' << ackedSeq << '\n';
        for (const auto& r : records) {
            out << r.seq << '\t' << escape(r.payload) << '\n';
        }
        out.flush();
        if (!out) {
            return std::unexpected(EventLogError{EventLogErrorCode::IoError, "cannot write temporary file"});
        }
    }
#ifdef _WIN32
    // Windows: MoveFileExW replaces the destination (MOVEFILE_REPLACE_EXISTING) and, with
    // MOVEFILE_WRITE_THROUGH, returns only after the move has reached the disk.
    // UNVERIFIED: this branch has not been compiled or run on Windows (see TODO.md).
    if (!MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        return std::unexpected(EventLogError{EventLogErrorCode::IoError,
                                             "MoveFileExW failed, error " + std::to_string(GetLastError())});
    }
#else
    std::error_code ec;
    std::filesystem::rename(tmp, path, ec);
    if (ec) {
        return std::unexpected(EventLogError{EventLogErrorCode::IoError, ec.message()});
    }
#endif
    return {};
}

}  // namespace

EventLog::EventLog(std::filesystem::path path, std::vector<EventRecord> records,
                   std::uint64_t lastSeq, std::uint64_t ackedSeq)
    : path_(std::move(path)), pending_(std::move(records)), lastSeq_(lastSeq), ackedSeq_(ackedSeq) {}

/**
 * @details
 * The state line, if present, must be the first line. It is parsed before any record, and
 * `lastSeq` is the maximum of the state line and every record sequence number, so a file
 * that lost its state line still never reuses a number.
 */
std::expected<EventLog, EventLogError> EventLog::open(const std::filesystem::path& path) {
    std::uint64_t lastSeq = 0;
    std::uint64_t ackedSeq = 0;
    std::vector<EventRecord> records;

    if (std::filesystem::exists(path)) {
        std::ifstream in(path, std::ios::binary);
        if (!in) {
            return std::unexpected(EventLogError{EventLogErrorCode::IoError, "cannot open log file"});
        }
        std::string line;
        bool first = true;
        while (std::getline(in, line)) {
            if (first && line.starts_with(kStatePrefix)) {
                first = false;
                const auto body = std::string_view(line).substr(kStatePrefix.size());
                const auto space = body.find(' ');
                if (space == std::string_view::npos) {
                    return std::unexpected(EventLogError{EventLogErrorCode::CorruptRecord, "bad state line"});
                }
                auto last = parseU64(body.substr(0, space));
                auto acked = parseU64(body.substr(space + 1));
                if (!last || !acked) {
                    return std::unexpected(EventLogError{EventLogErrorCode::CorruptRecord, "bad state line"});
                }
                lastSeq = *last;
                ackedSeq = *acked;
                continue;
            }
            first = false;
            const auto tab = line.find('\t');
            if (tab == std::string::npos) {
                return std::unexpected(EventLogError{EventLogErrorCode::CorruptRecord, "missing separator"});
            }
            auto seq = parseU64(std::string_view(line).substr(0, tab));
            if (!seq) {
                return std::unexpected(seq.error());
            }
            auto payload = unescape(line.substr(tab + 1));
            if (!payload) {
                return std::unexpected(payload.error());
            }
            if (*seq > lastSeq) {
                lastSeq = *seq;
            }
            if (*seq > ackedSeq) {
                records.push_back(EventRecord{*seq, std::move(*payload)});
            }
        }
    }
    return EventLog(path, std::move(records), lastSeq, ackedSeq);
}

/**
 * @details
 * The record is written with `std::ios::app` and flushed. The in-memory state is updated only
 * after the write succeeds, so a failed append leaves no phantom pending record.
 */
std::expected<std::uint64_t, EventLogError> EventLog::append(const std::string& payload) {
    const std::uint64_t seq = lastSeq_ + 1;
    {
        std::ofstream out(path_, std::ios::app | std::ios::binary);
        if (!out) {
            return std::unexpected(EventLogError{EventLogErrorCode::IoError, "cannot open log for append"});
        }
        out << seq << '\t' << escape(payload) << '\n';
        out.flush();
        if (!out) {
            return std::unexpected(EventLogError{EventLogErrorCode::IoError, "cannot write record"});
        }
    }
    lastSeq_ = seq;
    pending_.push_back(EventRecord{seq, payload});
    return seq;
}

/**
 * @details
 * The kept records are computed first and written with rewrite(). Only when the rewrite
 * succeeds are `pending_` and `ackedSeq_` replaced, so the in-memory state always matches the
 * file.
 */
std::expected<void, EventLogError> EventLog::ack(std::uint64_t seq) {
    if (seq > lastSeq_) {
        return std::unexpected(EventLogError{EventLogErrorCode::UnknownSeq, "ack beyond last appended seq"});
    }
    if (seq <= ackedSeq_) {
        return {};
    }
    std::vector<EventRecord> kept;
    for (auto& r : pending_) {
        if (r.seq > seq) {
            kept.push_back(std::move(r));
        }
    }
    if (auto done = rewrite(path_, lastSeq_, seq, kept); !done) {
        return std::unexpected(done.error());
    }
    pending_ = std::move(kept);
    ackedSeq_ = seq;
    return {};
}

const std::vector<EventRecord>& EventLog::pending() const noexcept {
    return pending_;
}

std::uint64_t EventLog::lastSeq() const noexcept {
    return lastSeq_;
}

std::uint64_t EventLog::ackedSeq() const noexcept {
    return ackedSeq_;
}

}  // namespace peacock
