/**
 * @file EventJournal.cpp
 * @brief Implementation of the receiving-side event journal.
 */
#include "Peacock/EventJournal.hpp"

#include "Peacock/AtomicFile.hpp"

#include <charconv>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <random>
#include <string_view>
#include <system_error>
#include <unistd.h>
#include <utility>

namespace peacock {

namespace {

/**
 * @brief Parses an unsigned integer that must span the whole text.
 * @param text Text to parse.
 * @return The value, or CorruptRecord.
 */
std::expected<std::uint64_t, EventLogError> parseSeq(std::string_view text) {
    std::uint64_t value = 0;
    const auto* end = text.data() + text.size();
    const auto [ptr, ec] = std::from_chars(text.data(), end, value);
    if (ec != std::errc{} || ptr != end || text.empty()) {
        return std::unexpected(EventLogError{EventLogErrorCode::CorruptRecord, "bad sequence number"});
    }
    return value;
}

constexpr std::string_view kBasePrefix = "#base ";

}  // namespace

std::string newIdentifier() {
    std::random_device device;
    char buffer[17];
    std::snprintf(buffer, sizeof(buffer), "%08x%08x", device(), device());
    return buffer;
}

bool isValidAgentId(std::string_view agentId) {
    if (agentId.empty() || agentId.size() > 64) {
        return false;
    }
    for (const char c : agentId) {
        const bool allowed = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                             c == '_' || c == '-';
        if (!allowed) {
            return false;
        }
    }
    return true;
}

EventJournal::EventJournal(std::filesystem::path path, std::uint64_t watermark)
    : path_(std::move(path)), watermark_(watermark) {}

std::expected<EventJournal, EventLogError> EventJournal::open(const std::filesystem::path& path) {
    std::uint64_t watermark = 0;
    std::error_code ec;
    if (!std::filesystem::exists(path, ec)) {
        return EventJournal(path, 0);
    }

    std::ifstream in(path, std::ios::binary);
    if (!in) {
        return std::unexpected(EventLogError{EventLogErrorCode::IoError, "cannot open journal"});
    }
    const std::string content((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    in.close();

    // Keep only complete lines. Anything after the last line feed was never acknowledged.
    const std::size_t complete = content.rfind('\n');
    const std::size_t keep = complete == std::string::npos ? 0 : complete + 1;
    if (keep != content.size()) {
        std::filesystem::resize_file(path, keep, ec);
        if (ec) {
            return std::unexpected(EventLogError{EventLogErrorCode::IoError, "cannot drop interrupted record"});
        }
    }

    std::string_view rest(content.data(), keep);
    if (rest.starts_with(kBasePrefix)) {
        const std::size_t eol = rest.find('\n');
        auto base = parseSeq(rest.substr(kBasePrefix.size(), eol - kBasePrefix.size()));
        if (!base) {
            return std::unexpected(base.error());
        }
        watermark = *base;
        rest.remove_prefix(eol + 1);
    }
    while (!rest.empty()) {
        const std::size_t eol = rest.find('\n');
        const std::string_view line = rest.substr(0, eol);
        rest.remove_prefix(eol + 1);
        const std::size_t tab = line.find('\t');
        if (tab == std::string_view::npos) {
            return std::unexpected(EventLogError{EventLogErrorCode::CorruptRecord, "missing separator"});
        }
        auto seq = parseSeq(line.substr(0, tab));
        if (!seq) {
            return std::unexpected(seq.error());
        }
        // Records are written in sequence without gaps, so any other order means the file was altered.
        if (*seq != watermark + 1) {
            return std::unexpected(EventLogError{EventLogErrorCode::CorruptRecord, "sequence is not contiguous"});
        }
        watermark = *seq;
    }
    return EventJournal(path, watermark);
}

std::expected<JournalOutcome, EventLogError> EventJournal::accept(std::uint64_t seq, const std::string& payload) {
    if (seq <= watermark_) {
        return JournalOutcome::Duplicate;
    }
    if (seq != watermark_ + 1) {
        return JournalOutcome::Gap;
    }
    if (payload.find_first_of("\n\r") != std::string::npos) {
        return std::unexpected(EventLogError{EventLogErrorCode::InvalidPayload, "payload spans several lines"});
    }

    const std::string line = std::to_string(seq) + '\t' + payload + '\n';
    FILE* out = std::fopen(path_.c_str(), "ab");
    if (out == nullptr) {
        return std::unexpected(EventLogError{EventLogErrorCode::IoError, "cannot open journal for append"});
    }
    const bool written = std::fwrite(line.data(), 1, line.size(), out) == line.size();
    const bool synced = written && std::fflush(out) == 0 && ::fsync(::fileno(out)) == 0;
    std::fclose(out);
    if (!synced) {
        return std::unexpected(EventLogError{EventLogErrorCode::IoError, "cannot write journal record"});
    }
    watermark_ = seq;
    return JournalOutcome::Accepted;
}

std::expected<void, EventLogError> EventJournal::rebase(std::uint64_t base) {
    const std::string content = std::string(kBasePrefix) + std::to_string(base) + "\n";
    if (auto written = writeFileAtomic(path_, content); !written) {
        return std::unexpected(EventLogError{EventLogErrorCode::IoError, written.error()});
    }
    watermark_ = base;
    return {};
}

std::uint64_t EventJournal::watermark() const noexcept {
    return watermark_;
}

}  // namespace peacock
