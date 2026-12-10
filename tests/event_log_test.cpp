/**
 * @file event_log_test.cpp
 * @brief Unit tests for peacock::EventLog.
 *
 * @details
 * Uses a minimal check macro instead of an external framework, so the test has no dependencies
 * beyond the standard library. Each test writes its files under the system temporary directory,
 * in `peacock_event_log_tests/`, and removes any leftovers before starting.
 *
 * The executable prints the number of checks and failures, and returns non-zero on any failure.
 * It is registered with CTest as `event_log` (see `CMakeLists.txt`).
 *
 * @see include/Peacock/EventLog.hpp
 * @see https://en.cppreference.com/w/cpp/filesystem/temp_directory_path
 */
#include "Peacock/EventLog.hpp"

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

namespace {

/// Number of CHECK evaluations performed so far.
int g_checks = 0;

/// Number of CHECK evaluations that failed.
int g_failures = 0;

/**
 * @def CHECK(cond)
 * @brief Evaluates @p cond, counts the check and reports the source line on failure.
 *
 * @details
 * Execution continues after a failed check, so one run reports every failure.
 *
 * @param cond Boolean expression to verify.
 */
#define CHECK(cond)                                                              \
    do {                                                                         \
        ++g_checks;                                                              \
        if (!(cond)) {                                                           \
            ++g_failures;                                                        \
            std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); \
        }                                                                        \
    } while (0)

/**
 * @brief Returns a clean path for a test log file.
 *
 * @details
 * Creates the test directory if needed and removes the file and its `.tmp` companion, so that
 * every test starts from an empty log.
 *
 * @param name File name inside the test directory.
 * @return Absolute path to the file, which does not exist yet.
 */
std::filesystem::path freshPath(const char* name) {
    auto dir = std::filesystem::temp_directory_path() / "peacock_event_log_tests";
    std::filesystem::create_directories(dir);
    auto p = dir / name;
    std::filesystem::remove(p);
    std::filesystem::remove(p.string() + ".tmp");
    return p;
}

/**
 * @brief Reads a whole file as bytes.
 *
 * @param p File to read.
 * @return File content, or an empty string if the file cannot be opened.
 */
std::string readAll(const std::filesystem::path& p) {
    std::ifstream in(p, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), {});
}

/**
 * @brief Checks that sequence numbers start at 1 and increase by one.
 *
 * @see peacock::EventLog::append
 */
void testAppendAssignsMonotonicSeq() {
    auto log = peacock::EventLog::open(freshPath("append.log"));
    CHECK(log.has_value());
    auto a = log->append("one");
    auto b = log->append("two");
    CHECK(a.has_value() && *a == 1);
    CHECK(b.has_value() && *b == 2);
    CHECK(log->lastSeq() == 2);
    CHECK(log->pending().size() == 2);
}

/**
 * @brief Checks that pending records and the sequence counter survive a reopen.
 *
 * @see peacock::EventLog::open
 */
void testReopenKeepsPendingAndSeq() {
    auto path = freshPath("reopen.log");
    {
        auto log = peacock::EventLog::open(path);
        CHECK(log.has_value());
        (void)log->append("alpha");
        (void)log->append("beta");
    }
    auto log = peacock::EventLog::open(path);
    CHECK(log.has_value());
    CHECK(log->pending().size() == 2);
    CHECK(log->pending()[0].payload == "alpha");
    CHECK(log->pending()[1].payload == "beta");
    auto c = log->append("gamma");
    CHECK(c.has_value() && *c == 3);
}

/**
 * @brief Checks that ack() removes acknowledged records from memory and from the file.
 *
 * @details
 * Also checks that the temporary file used by the atomic rewrite is gone afterwards.
 *
 * @see peacock::EventLog::ack
 */
void testAckRemovesAndCompacts() {
    auto path = freshPath("ack.log");
    auto log = peacock::EventLog::open(path);
    CHECK(log.has_value());
    for (int i = 0; i < 5; ++i) {
        (void)log->append("e" + std::to_string(i));
    }
    CHECK(log->ack(3).has_value());
    CHECK(log->ackedSeq() == 3);
    CHECK(log->pending().size() == 2);
    CHECK(log->pending().front().seq == 4);
    CHECK(!std::filesystem::exists(path.string() + ".tmp"));
    const auto text = readAll(path);
    CHECK(text.find("e0") == std::string::npos);
    CHECK(text.find("e4") != std::string::npos);
}

/**
 * @brief Checks that acknowledging twice is harmless and acknowledging a future number fails.
 *
 * @see peacock::EventLog::ack
 */
void testAckIsIdempotentAndRejectsFuture() {
    auto log = peacock::EventLog::open(freshPath("ack_edge.log"));
    CHECK(log.has_value());
    (void)log->append("only");
    CHECK(log->ack(1).has_value());
    CHECK(log->ack(1).has_value());
    CHECK(log->pending().empty());
    auto bad = log->ack(99);
    CHECK(!bad.has_value());
    CHECK(!bad.has_value() && bad.error().code == peacock::EventLogErrorCode::UnknownSeq);
}

/**
 * @brief Checks that sequence numbers are not reused after every record is acknowledged.
 *
 * @details
 * Without the state line, a log with no pending records would restart numbering at 1 after a
 * reopen. This test fails if that happens.
 *
 * @see peacock::EventLog::open
 */
void testSeqSurvivesFullAckAndReopen() {
    auto path = freshPath("full_ack.log");
    {
        auto log = peacock::EventLog::open(path);
        CHECK(log.has_value());
        (void)log->append("x");
        (void)log->append("y");
        CHECK(log->ack(2).has_value());
    }
    auto log = peacock::EventLog::open(path);
    CHECK(log.has_value());
    CHECK(log->pending().empty());
    CHECK(log->lastSeq() == 2);
    auto next = log->append("z");
    CHECK(next.has_value() && *next == 3);
}

/**
 * @brief Checks that payloads with LF, CR and backslash round-trip through the file.
 *
 * @see peacock::EventLog::append
 */
void testPayloadEscaping() {
    auto path = freshPath("escape.log");
    const std::string tricky = "line1\nline2\r\\end\\n";
    {
        auto log = peacock::EventLog::open(path);
        CHECK(log.has_value());
        (void)log->append(tricky);
    }
    auto log = peacock::EventLog::open(path);
    CHECK(log.has_value());
    CHECK(log->pending().size() == 1);
    CHECK(log->pending().front().payload == tricky);
}

/**
 * @brief Checks that a line without a tab separator is rejected as CorruptRecord.
 *
 * @see peacock::EventLog::open
 */
void testCorruptFileIsRejected() {
    auto path = freshPath("corrupt.log");
    {
        std::ofstream out(path, std::ios::binary);
        out << "this line has no tab\n";
    }
    auto log = peacock::EventLog::open(path);
    CHECK(!log.has_value());
    CHECK(!log.has_value() && log.error().code == peacock::EventLogErrorCode::CorruptRecord);
}

}  // namespace

/**
 * @brief Runs every EventLog test and reports the totals.
 *
 * @return 0 if every check passed, 1 otherwise.
 */
int main() {
    testAppendAssignsMonotonicSeq();
    testReopenKeepsPendingAndSeq();
    testAckRemovesAndCompacts();
    testAckIsIdempotentAndRejectsFuture();
    testSeqSurvivesFullAckAndReopen();
    testPayloadEscaping();
    testCorruptFileIsRejected();
    std::printf("event_log: %d checks, %d failed\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
