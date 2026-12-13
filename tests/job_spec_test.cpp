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
 * @details Templates: `sim/1` (valid, accepts input args), `sim/2` (unknown member), `sim/3` (undeclared
 *          placeholder), `prog/1` (placeholder in command), `wd/1` (placeholder in workdir), `fixed/1`
 *          (input args not allowed).
 */
std::filesystem::path makeTemplates() {
    const auto root = std::filesystem::temp_directory_path() / "peacock_job_spec_test";
    std::filesystem::remove_all(root);
    for (const char* dir : {"sim", "prog", "wd", "fixed", "ram", "esc"}) {
        std::filesystem::create_directories(root / dir);
    }
    std::ofstream(root / "sim" / "1.json")
        << R"({"command":"/usr/bin/solver","args":["--mesh","{mesh}","--threads","{threads}"],)"
        << R"("workdir":"/tmp","options":{"mesh":"coarse","threads":"4"},"allowInputArgs":true,"ramMb":512})";
    std::ofstream(root / "sim" / "2.json")
        << R"({"command":"/usr/bin/solver","args":[],"extra":true,"ramMb":512})";
    std::ofstream(root / "sim" / "3.json") << R"({"command":"/bin/echo","args":["{unknown}"],"ramMb":512})";
    std::ofstream(root / "prog" / "1.json") << R"({"command":"/bin/{prog}","args":[],"options":{"prog":"rm"},"ramMb":512})";
    std::ofstream(root / "wd" / "1.json")
        << R"({"command":"/bin/true","args":[],"workdir":"/tmp/{dir}","options":{"dir":"x"},"ramMb":512})";
    std::ofstream(root / "fixed" / "1.json") << R"({"command":"/bin/true","args":["--fixed"],"ramMb":512})";
    // esc/1: doubled braces are literal, a single placeholder still works next to them.
    // esc/2: a lone '}' is rejected. esc/3: "{{mesh}" reads as a literal "{" then a lone '}', so it is rejected.
    std::ofstream(root / "esc" / "1.json")
        << R"({"command":"/bin/true","args":["a{{b}}c","{{{mesh}}}"],"options":{"mesh":"x"},"ramMb":512})";
    std::ofstream(root / "esc" / "2.json") << R"({"command":"/bin/true","args":["a}"],"ramMb":512})";
    std::ofstream(root / "esc" / "3.json") << R"({"command":"/bin/true","args":["{{mesh}"],"ramMb":512})";
    // ram/1: no ramMb; ram/2: ramMb zero; ram/3: priority is text; ram/4: ramMb and priority given.
    std::ofstream(root / "ram" / "1.json") << R"({"command":"/bin/true","args":[]})";
    std::ofstream(root / "ram" / "2.json") << R"({"command":"/bin/true","args":[],"ramMb":0})";
    std::ofstream(root / "ram" / "3.json") << R"({"command":"/bin/true","args":[],"ramMb":512,"priority":"high"})";
    std::ofstream(root / "ram" / "4.json") << R"({"command":"/bin/true","args":[],"ramMb":2048,"priority":5})";
    return root;
}

/** @brief Returns true when the request is accepted. */
bool accepted(const std::string& body, const std::filesystem::path& templates) {
    return peacock::parseJobRequest(body, templates).has_value();
}

}  // namespace

int main() {
    const auto templates = makeTemplates();

    // Direct commands are not accepted in any form.
    CHECK(!accepted(R"({"command":"/bin/echo","args":["a"]})", templates));
    CHECK(!accepted(R"({"command":"/bin/true","workdir":"/tmp"})", templates));
    CHECK(!accepted(R"({"args":["a"]})", templates));
    CHECK(!accepted(R"({"command":"/bin/true","template":{"name":"sim","version":"1"}})", templates));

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
    {
        // A template that sets no workdir yields an empty one: the attempt directory is used.
        const auto spec = peacock::parseJobRequest(R"({"template":{"name":"fixed","version":"1"}})", templates);
        CHECK(spec.has_value());
        if (spec) {
            CHECK(spec->workdir.empty());
            CHECK((spec->args == std::vector<std::string>{"--fixed"}));
        }
    }

    // Template reference errors.
    CHECK(!accepted(R"({"template":{"name":"sim","version":"1","options":{"nope":"x"}}})", templates));
    CHECK(!accepted(R"({"template":{"name":"sim","version":"9"}})", templates));
    CHECK(!accepted(R"({"template":{"name":"../sim","version":"1"}})", templates));
    CHECK(!accepted(R"({"template":{"name":".hidden","version":"1"}})", templates));
    CHECK(!accepted(R"({"template":{"name":"sim"}})", templates));
    CHECK(!accepted(R"({"template":{"name":"sim","version":"1","extra":1}})", templates));
    // A request cannot set the working directory, whatever the template allows.
    CHECK(!accepted(R"({"template":{"name":"sim","version":"1","workdir":"/etc"}})", templates));

    // Doubled braces: "{{" and "}}" are literal, and "{{{mesh}}}" is "{" + value + "}".
    {
        const auto spec = peacock::parseJobRequest(R"({"template":{"name":"esc","version":"1"}})", templates);
        CHECK(spec.has_value());
        if (spec) {
            CHECK((spec->args == std::vector<std::string>{"a{b}c", "{x}"}));
        }
    }
    CHECK(!accepted(R"({"template":{"name":"esc","version":"2"}})", templates));   // lone '}'
    CHECK(!accepted(R"({"template":{"name":"esc","version":"3"}})", templates));   // "{{mesh}": lone '}'

    // Template file errors.
    CHECK(!accepted(R"({"template":{"name":"sim","version":"2"}})", templates));   // unknown member
    CHECK(!accepted(R"({"template":{"name":"sim","version":"3"}})", templates));   // undeclared placeholder
    CHECK(!accepted(R"({"template":{"name":"prog","version":"1"}})", templates));  // placeholder in command
    CHECK(!accepted(R"({"template":{"name":"wd","version":"1"}})", templates));    // placeholder in workdir

    // Option values and input arguments cannot inject flags or NUL bytes.
    CHECK(!accepted(R"({"template":{"name":"sim","version":"1","options":{"mesh":"-rf"}}})", templates));
    CHECK(!accepted(R"({"template":{"name":"sim","version":"1","inputArgs":["-rf"]}})", templates));
    CHECK(!accepted(R"({"template":{"name":"sim","version":"1","options":{"mesh":"a\u0000b"}}})", templates));

    // Input arguments only when the template allows them.
    CHECK(!accepted(R"({"template":{"name":"fixed","version":"1","inputArgs":["in.dat"]}})", templates));

    // Malformed bodies.
    CHECK(!accepted("not json", templates));
    CHECK(!accepted(R"(["template"])", templates));
    CHECK(!accepted("", templates));

    // Memory estimate and priority: required, positive and integer; priority defaults to 0.
    CHECK(!accepted(R"({"template":{"name":"ram","version":"1"}})", templates));
    CHECK(!accepted(R"({"template":{"name":"ram","version":"2"}})", templates));
    CHECK(!accepted(R"({"template":{"name":"ram","version":"3"}})", templates));
    const auto withPriority = peacock::parseJobRequest(R"({"template":{"name":"ram","version":"4"}})", templates);
    CHECK(withPriority.has_value());
    if (withPriority) {
        CHECK(withPriority->ramMb == 2048);
        CHECK(withPriority->priority == 5);
    }
    const auto sim = peacock::parseJobRequest(R"({"template":{"name":"sim","version":"1"}})", templates);
    CHECK(sim.has_value());
    if (sim) {
        CHECK(sim->ramMb == 512);
        CHECK(sim->priority == 0);
    }

    // Dispatch spec: the expanded job the central sends to the agent.
    const auto good = peacock::parseDispatchSpec(
        R"({"command":"/bin/sleep","args":["60"],"ramMb":100,"priority":3,"workdir":"/tmp"})");
    CHECK(good.has_value());
    if (good) {
        CHECK(good->command == "/bin/sleep");
        CHECK(good->args.size() == 1 && good->args[0] == "60");
        CHECK(good->ramMb == 100);
        CHECK(good->priority == 3);
        CHECK(good->workdir == "/tmp");
    }
    CHECK(peacock::parseDispatchSpec(R"({"command":"/bin/true","ramMb":1})").has_value());
    CHECK(!peacock::parseDispatchSpec(R"({"args":[],"ramMb":1})").has_value());           // command missing
    CHECK(!peacock::parseDispatchSpec(R"({"command":"","ramMb":1})").has_value());        // empty command
    CHECK(!peacock::parseDispatchSpec(R"({"command":"/bin/true"})").has_value());         // ramMb missing
    CHECK(!peacock::parseDispatchSpec(R"({"command":"/bin/true","ramMb":0})").has_value());
    CHECK(!peacock::parseDispatchSpec(R"({"command":"/bin/true","ramMb":"8"})").has_value());
    CHECK(!peacock::parseDispatchSpec(R"({"command":"/bin/true","ramMb":1,"priority":5000})").has_value());
    CHECK(!peacock::parseDispatchSpec(R"({"command":"/bin/true","ramMb":1,"workdir":"rel"})").has_value());
    CHECK(!peacock::parseDispatchSpec(R"({"command":"/bin/true","ramMb":1,"template":{}})").has_value());
    CHECK(!peacock::parseDispatchSpec(R"({"template":{"name":"sim","version":"1"}})").has_value());

    // Round trip: what the central serializes, the agent parses back unchanged.
    peacock::JobSpec job;
    job.command = "/bin/echo";
    job.args = {"a \"quoted\" arg", "back\\slash", "line\nbreak"};
    job.workdir = "/var/tmp";
    job.ramMb = 2048;
    job.priority = -7;
    const auto back = peacock::parseDispatchSpec(peacock::serializeDispatchSpec(job));
    CHECK(back.has_value());
    if (back) {
        CHECK(back->command == job.command);
        CHECK(back->args == job.args);
        CHECK(back->workdir == job.workdir);
        CHECK(back->ramMb == job.ramMb);
        CHECK(back->priority == job.priority);
    }

    std::filesystem::remove_all(templates);
    std::printf("job_spec: %d checks, %d failed\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
