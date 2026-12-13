/**
 * @file EventLog.cpp
 * @brief Implementation of the persistent event log.
 */
#include "Peacock/EventLog.hpp"

#include <charconv>
#include <cstdio>
#include <fstream>
#include <string_view>
#include <system_error>
#include <unistd.h>

#include <utility>

namespace peacock {

namespace {

constexpr std::string_view kStatePrefix = "#state ";

/**
 * @brief Flushes a stdio stream and forces its data to the disk.
 * @param file Open stream.
 * @return true if both steps succeeded.
 */
bool syncFile(FILE* file) {
    return std::fflush(file) == 0 && ::fsync(::fileno(file)) == 0;
}

/**
 * @brief Escapes a payload so that it fits on one line.
 * @param in Raw payload.
 * @return Escaped payload.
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
 * @param in Escaped payload.
 * @return Raw payload, or an error if an escape sequence is invalid.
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
 * @brief Parses an unsigned integer that must span the whole string.
 * @param text Text to parse.
 * @return The value, or an error.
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
 * @brief Writes the state line and the given records to @p path atomically.
 * @param path Destination file.
 * @param lastSeq Highest sequence number ever assigned.
 * @param ackedSeq Highest acknowledged sequence number.
 * @param records Records to keep.
 * @return Success, or an I/O error.
 */
std::expected<void, EventLogError> rewrite(const std::filesystem::path& path, std::uint64_t lastSeq,
                                           std::uint64_t ackedSeq,
                                           const std::vector<EventRecord>& records) {
    std::string content;
    content += std::string(kStatePrefix) + std::to_string(lastSeq) + ' ' + std::to_string(ackedSeq) + '\n';
    for (const auto& r : records) {
        content += std::to_string(r.seq) + '\t' + escape(r.payload) + '\n';
    }

    auto tmp = path;
    tmp += ".tmp";
    FILE* out = std::fopen(tmp.c_str(), "wb");
    if (out == nullptr) {
        return std::unexpected(EventLogError{EventLogErrorCode::IoError, "cannot open temporary file"});
    }
    const bool written = std::fwrite(content.data(), 1, content.size(), out) == content.size();
    // The file must reach the disk before the rename: otherwise a crash can leave an empty log.
    const bool synced = written && syncFile(out);
    std::fclose(out);
    if (!synced) {
        return std::unexpected(EventLogError{EventLogErrorCode::IoError, "cannot write temporary file"});
    }
    std::error_code ec;
    std::filesystem::rename(tmp, path, ec);
    if (ec) {
        return std::unexpected(EventLogError{EventLogErrorCode::IoError, ec.message()});
    }
    return {};
}

}  // namespace

EventLog::EventLog(std::filesystem::path path, std::vector<EventRecord> records,
                   std::uint64_t lastSeq, std::uint64_t ackedSeq)
    : path_(std::move(path)), pending_(std::move(records)), lastSeq_(lastSeq), ackedSeq_(ackedSeq) {}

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

std::expected<std::uint64_t, EventLogError> EventLog::append(const std::string& payload) {
    const std::uint64_t seq = lastSeq_ + 1;
    const std::string line = std::to_string(seq) + '\t' + escape(payload) + '\n';
    FILE* out = std::fopen(path_.c_str(), "ab");
    if (out == nullptr) {
        return std::unexpected(EventLogError{EventLogErrorCode::IoError, "cannot open log for append"});
    }
    // The record must be on the disk before the caller treats the event as logged.
    const bool written = std::fwrite(line.data(), 1, line.size(), out) == line.size();
    const bool synced = written && syncFile(out);
    std::fclose(out);
    if (!synced) {
        return std::unexpected(EventLogError{EventLogErrorCode::IoError, "cannot write record"});
    }
    lastSeq_ = seq;
    pending_.push_back(EventRecord{seq, payload});
    return seq;
}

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
