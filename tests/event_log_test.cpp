/**
 * @file event_log_test.cpp
 * @brief Unit tests for peacock::EventLog. Uses a minimal harness, no external test framework.
 */
#include "Peacock/EventLog.hpp"

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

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
    auto dir = std::filesystem::temp_directory_path() / "peacock_event_log_tests";
    std::filesystem::create_directories(dir);
    auto p = dir / name;
    std::filesystem::remove(p);
    std::filesystem::remove(p.string() + ".tmp");
    return p;
}

std::string readAll(const std::filesystem::path& p) {
    std::ifstream in(p, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), {});
}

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
