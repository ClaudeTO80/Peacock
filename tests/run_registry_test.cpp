/**
 * @file run_registry_test.cpp
 * @brief Unit tests for peacock::RunRegistry. Uses a minimal harness, no external test framework.
 */
#include "Peacock/RunRegistry.hpp"

#include <atomic>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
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

/**
 * @brief Returns a fresh, empty directory for one test case.
 * @param name Test case name, used as directory name.
 * @return Path of the created directory.
 */
std::filesystem::path freshRoot(const char* name) {
    auto dir = std::filesystem::temp_directory_path() / "peacock_run_registry_tests" / name;
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    return dir;
}

void testIdValidation() {
    using peacock::RunRegistry;
    CHECK(RunRegistry::isValidAttemptId("a"));
    CHECK(RunRegistry::isValidAttemptId("run-01_X"));
    CHECK(RunRegistry::isValidAttemptId(std::string(64, 'z')));
    CHECK(!RunRegistry::isValidAttemptId(""));
    CHECK(!RunRegistry::isValidAttemptId(std::string(65, 'z')));
    CHECK(!RunRegistry::isValidAttemptId("../x"));
    CHECK(!RunRegistry::isValidAttemptId("a/b"));
    CHECK(!RunRegistry::isValidAttemptId("a b"));
    CHECK(!RunRegistry::isValidAttemptId("a.b"));
}

void testFirstStartIsCreatedAndSecondIsExisting() {
    peacock::RunRegistry registry(freshRoot("first_then_existing"));

    auto first = registry.start("att-1");
    CHECK(first.has_value());
    if (first) {
        CHECK(first->outcome == peacock::StartOutcome::Created);
        CHECK(first->state == "ACCEPTED");
    }

    auto second = registry.start("att-1");
    CHECK(second.has_value());
    if (second) {
        CHECK(second->outcome == peacock::StartOutcome::Existing);
        CHECK(second->state == "ACCEPTED");
    }
}

void testAttemptsAreIndependent() {
    peacock::RunRegistry registry(freshRoot("independent"));
    auto a = registry.start("att-a");
    auto b = registry.start("att-b");
    CHECK(a.has_value() && a->outcome == peacock::StartOutcome::Created);
    CHECK(b.has_value() && b->outcome == peacock::StartOutcome::Created);
}

void testInvalidIdIsRejected() {
    peacock::RunRegistry registry(freshRoot("invalid_id"));
    auto result = registry.start("../escape");
    CHECK(!result.has_value());
    if (!result) {
        CHECK(result.error().code == peacock::RunRegistryErrorCode::InvalidAttemptId);
    }
}

void testHeldLockWithoutStateIsInProgress() {
    auto root = freshRoot("lock_without_state");
    std::filesystem::create_directories(root / "att-held");  // lock taken, state not written yet
    peacock::RunRegistry registry(root);
    auto result = registry.start("att-held");
    CHECK(result.has_value());
    if (result) {
        CHECK(result->outcome == peacock::StartOutcome::InProgress);
        CHECK(result->state.empty());
    }
}

void testRootUnderFileIsIoError() {
    auto base = freshRoot("root_is_file");
    auto blocker = base / "not_a_dir";
    std::ofstream(blocker) << "x";
    peacock::RunRegistry registry(blocker / "runs");
    auto result = registry.start("att-1");
    CHECK(!result.has_value());
    if (!result) {
        CHECK(result.error().code == peacock::RunRegistryErrorCode::IoError);
    }
}

void testConcurrentStartAdmitsExactlyOne() {
    peacock::RunRegistry registry(freshRoot("concurrent"));
    constexpr int kThreads = 16;
    std::atomic<int> created{0};
    std::atomic<int> errors{0};
    std::vector<std::thread> threads;
    threads.reserve(kThreads);
    for (int i = 0; i < kThreads; ++i) {
        threads.emplace_back([&] {
            auto result = registry.start("att-race");
            if (!result) {
                ++errors;
            } else if (result->outcome == peacock::StartOutcome::Created) {
                ++created;
            }
        });
    }
    for (auto& t : threads) {
        t.join();
    }
    CHECK(errors.load() == 0);
    CHECK(created.load() == 1);
}

}  // namespace

int main() {
    testIdValidation();
    testFirstStartIsCreatedAndSecondIsExisting();
    testAttemptsAreIndependent();
    testInvalidIdIsRejected();
    testHeldLockWithoutStateIsInProgress();
    testRootUnderFileIsIoError();
    testConcurrentStartAdmitsExactlyOne();

    std::printf("run_registry: %d checks, %d failed\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
