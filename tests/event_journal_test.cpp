/**
 * @file event_journal_test.cpp
 * @brief Unit tests for peacock::EventJournal and peacock::isValidAgentId. Minimal harness, no framework.
 */
#include "Peacock/EventJournal.hpp"

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

namespace {

int g_failures = 0;
int g_checks = 0;

#define CHECK(cond)                                                              \
    do {                                                                         \
        ++g_checks;                                                              \
        if (!(cond)) {                                                           \
            ++g_failures;                                                        \
            std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); \
        }                                                                        \
    } while (0)

std::filesystem::path freshPath(const char* name) {
    auto dir = std::filesystem::temp_directory_path() / "peacock_event_journal_tests";
    std::filesystem::create_directories(dir);
    auto p = dir / name;
    std::filesystem::remove(p);
    return p;
}

std::string readAll(const std::filesystem::path& p) {
    std::ifstream in(p, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), {});
}

void testAcceptsNextSequenceAndRejectsDuplicates() {
    const auto path = freshPath("accept.journal");
    auto journal = peacock::EventJournal::open(path);
    CHECK(journal.has_value());
    CHECK(journal->watermark() == 0);

    auto first = journal->accept(1, R"({"a":1})");
    CHECK(first.has_value() && *first == peacock::JournalOutcome::Accepted);
    auto second = journal->accept(2, R"({"a":2})");
    CHECK(second.has_value() && *second == peacock::JournalOutcome::Accepted);
    CHECK(journal->watermark() == 2);

    // A resent event is recognised and not written twice.
    auto again = journal->accept(2, R"({"a":2})");
    CHECK(again.has_value() && *again == peacock::JournalOutcome::Duplicate);
    CHECK(readAll(path) == "1\t{\"a\":1}\n2\t{\"a\":2}\n");
}

void testGapIsReportedAndNotStored() {
    const auto path = freshPath("gap.journal");
    auto journal = peacock::EventJournal::open(path);
    CHECK(journal.has_value());
    auto gap = journal->accept(3, R"({"a":3})");
    CHECK(gap.has_value() && *gap == peacock::JournalOutcome::Gap);
    CHECK(journal->watermark() == 0);
    CHECK(readAll(path).empty());
}

void testMultiLinePayloadIsRefused() {
    const auto path = freshPath("multiline.journal");
    auto journal = peacock::EventJournal::open(path);
    CHECK(journal.has_value());
    auto bad = journal->accept(1, "{\n}");
    CHECK(!bad.has_value() && bad.error().code == peacock::EventLogErrorCode::InvalidPayload);
    CHECK(journal->watermark() == 0);
}

void testReopenKeepsWatermark() {
    const auto path = freshPath("reopen.journal");
    {
        auto journal = peacock::EventJournal::open(path);
        CHECK(journal.has_value());
        (void)journal->accept(1, "{}");
        (void)journal->accept(2, "{}");
    }
    auto reopened = peacock::EventJournal::open(path);
    CHECK(reopened.has_value());
    CHECK(reopened->watermark() == 2);
    auto dup = reopened->accept(2, "{}");
    CHECK(dup.has_value() && *dup == peacock::JournalOutcome::Duplicate);
    auto next = reopened->accept(3, "{}");
    CHECK(next.has_value() && *next == peacock::JournalOutcome::Accepted);
}

void testInterruptedLastRecordIsDiscarded() {
    // The last write was cut before its line feed: that event was never acknowledged, so it is not kept
    // and the agent sends it again.
    const auto path = freshPath("torn.journal");
    {
        std::ofstream out(path, std::ios::binary);
        out << "1\t{}\n2\t{\"cut";
    }
    auto journal = peacock::EventJournal::open(path);
    CHECK(journal.has_value());
    CHECK(journal->watermark() == 1);
    CHECK(readAll(path) == "1\t{}\n");
    auto resent = journal->accept(2, "{}");
    CHECK(resent.has_value() && *resent == peacock::JournalOutcome::Accepted);
    CHECK(readAll(path) == "1\t{}\n2\t{}\n");
}

void testNonContiguousFileIsCorrupt() {
    const auto path = freshPath("corrupt.journal");
    {
        std::ofstream out(path, std::ios::binary);
        out << "1\t{}\n3\t{}\n";
    }
    auto journal = peacock::EventJournal::open(path);
    CHECK(!journal.has_value() && journal.error().code == peacock::EventLogErrorCode::CorruptRecord);
}

void testRebaseStartsAfterBase() {
    const auto path = freshPath("rebase.journal");
    auto journal = peacock::EventJournal::open(path);
    CHECK(journal.has_value());
    (void)journal->accept(1, "{}");
    (void)journal->accept(2, "{}");

    // A snapshot covering events up to 10 replaces the journal: the next event must be 11.
    auto rebased = journal->rebase(10);
    CHECK(rebased.has_value());
    CHECK(journal->watermark() == 10);
    CHECK(readAll(path) == "#base 10\n");
    auto gap = journal->accept(12, "{}");
    CHECK(gap.has_value() && *gap == peacock::JournalOutcome::Gap);
    auto next = journal->accept(11, "{\"n\":11}");
    CHECK(next.has_value() && *next == peacock::JournalOutcome::Accepted);
    CHECK(readAll(path) == "#base 10\n11\t{\"n\":11}\n");

    // The base survives a restart, and an old duplicate is still recognised.
    auto reopened = peacock::EventJournal::open(path);
    CHECK(reopened.has_value());
    CHECK(reopened->watermark() == 11);
    auto dup = reopened->accept(11, "{}");
    CHECK(dup.has_value() && *dup == peacock::JournalOutcome::Duplicate);
}

void testAgentIdRules() {
    CHECK(peacock::isValidAgentId("node-01_A"));
    CHECK(!peacock::isValidAgentId(""));
    CHECK(!peacock::isValidAgentId("a/b"));
    CHECK(!peacock::isValidAgentId("a b"));
    CHECK(!peacock::isValidAgentId(std::string(65, 'a')));
}

}  // namespace

int main() {
    testAcceptsNextSequenceAndRejectsDuplicates();
    testGapIsReportedAndNotStored();
    testMultiLinePayloadIsRefused();
    testReopenKeepsWatermark();
    testInterruptedLastRecordIsDiscarded();
    testNonContiguousFileIsCorrupt();
    testRebaseStartsAfterBase();
    testAgentIdRules();
    std::printf("event_journal: %d checks, %d failed\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
