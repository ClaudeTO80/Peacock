/**
 * @file job_spec_test.cpp
 * @brief Unit tests for peacock::parseJobRequest(). Uses a minimal harness.
 */
#include "Peacock/JobSpec.hpp"

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace {

int g_failures = 0;
int g_checks = 0;

#define CHECK(cond)                                                                      \
    do {                                                                                 \
        ++g_checks;                                                                      \
        if (!(cond)) {                                                                   \
            ++g_failures;                                                                \
            std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); \
        }                                                                                \
    } while (0)

/**
 * @brief Creates the templates directory used by the tests and returns its path.
 * @details Layout: `sim/1.json` declares options `mesh` (default "coarse") and `threads` (default "4").
 */
std::filesystem::path makeTemplates() {
    const auto root = std::filesystem::temp_directory_path() / "peacock_job_spec_test";
    std::filesystem::remove_all(root);
    std::filesystem::create_directories(root / "sim");
    std::ofstream(root / "sim" / "1.json")
        << R"({"command":"/usr/bin/solver","args":["--mesh","{mesh}","--threads","{threads}"],)"
        << R"("workdir":"/tmp","options":{"mesh":"coarse","threads":"4"}})";
    std::ofstream(root / "sim" / "2.json")
        << R"({"command":"/usr/bin/solver","args":["--mesh","{mesh}"],"options":{"mesh":"coarse"},)"
        << R"("extra":true})";
    std::ofstream(root / "sim" / "3.json") << R"({"command":"/bin/echo {unknown}"})";
    return root;
}

/** @brief Returns true when the request is accepted. */
bool accepted(const std::string& body, const std::filesystem::path& templates) {
    return peacock::parseJobRequest(body, templates).has_value();
}

}  // namespace

int main() {
    const auto templates = makeTemplates();

    // Direct form.
    {
        const auto spec = peacock::parseJobRequest(
            R"({"command":"/bin/echo","args":["a","b"],"workdir":"/tmp"})", templates);
        CHECK(spec.has_value());
        if (spec) {
            CHECK(spec->command == "/bin/echo");
            CHECK((spec->args == std::vector<std::string>{"a", "b"}));
            CHECK(spec->workdir == "/tmp");
        }
    }
    {
        const auto spec = peacock::parseJobRequest(R"({"command":"/bin/true"})", templates);
        CHECK(spec.has_value());
        if (spec) {
            CHECK(spec->args.empty());
            CHECK(spec->workdir.empty());
        }
    }
    CHECK(!accepted(R"({"command":"/bin/true","workdir":"relative/dir"})", templates));
    CHECK(!accepted(R"({"args":["a"]})", templates));
    CHECK(!accepted(R"({"command":""})", templates));
    CHECK(!accepted(R"({"command":5})", templates));
    CHECK(!accepted(R"({"command":"/bin/true","args":"a"})", templates));
    CHECK(!accepted(R"({"command":"/bin/true","args":[1]})", templates));
    CHECK(!accepted(R"({"command":"/bin/true","shell":"sh"})", templates));

    // Template form: defaults, overrides and input arguments.
    {
        const auto spec = peacock::parseJobRequest(
            R"({"template":{"name":"sim","version":"1","inputArgs":["in.dat"]}})", templates);
        CHECK(spec.has_value());
        if (spec) {
            CHECK(spec->command == "/usr/bin/solver");
            CHECK((spec->args == std::vector<std::string>{"--mesh", "coarse", "--threads", "4", "in.dat"}));
            CHECK(spec->workdir == "/tmp");
        }
    }
    {
        const auto spec = peacock::parseJobRequest(
            R"({"template":{"name":"sim","version":"1","options":{"mesh":"fine"}}})", templates);
        CHECK(spec.has_value());
        if (spec) {
            CHECK((spec->args == std::vector<std::string>{"--mesh", "fine", "--threads", "4"}));
        }
    }
    CHECK(!accepted(R"({"template":{"name":"sim","version":"1","options":{"nope":"x"}}})", templates));
    CHECK(!accepted(R"({"template":{"name":"sim","version":"9"}})", templates));
    CHECK(!accepted(R"({"template":{"name":"../sim","version":"1"}})", templates));
    CHECK(!accepted(R"({"template":{"name":".hidden","version":"1"}})", templates));
    CHECK(!accepted(R"({"template":{"name":"sim"}})", templates));
    CHECK(!accepted(R"({"template":{"name":"sim","version":"2","options":{"mesh":"fine"}}, "command":"x"})",
                    templates));
    CHECK(!accepted(R"({"template":{"name":"sim","version":"3"}})", templates));
    CHECK(!accepted(R"({"template":{"name":"sim","version":"2"}})", templates));  // unknown member in file
    CHECK(!accepted(R"({"template":{"name":"sim","version":"1","extra":1}})", templates));

    // Malformed bodies.
    CHECK(!accepted("not json", templates));
    CHECK(!accepted(R"(["command"])", templates));
    CHECK(!accepted("", templates));

    std::filesystem::remove_all(templates);
    std::printf("job_spec: %d checks, %d failed\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
