/**
 * @file main.cpp
 * @brief Detached wrapper that owns one job process and records its identity and exit status.
 * @details Usage: `peacock_wrapper --attempt-dir DIR [--workdir DIR] -- COMMAND [ARGS...]`
 *
 *          The wrapper starts COMMAND with TK4CPP::Process, writes `identity` (see
 *          docs/Peacock-wrapper-formato-file.md, section 3), waits for it while polling for a
 *          `cancel_requested` marker, and finally writes `exitcode` atomically. Standard output and error of the
 *          job go to `stdout.log` and `stderr.log` in the attempt directory; the wrapper's own diagnostics go to
 *          stderr, which the agent redirects to `wrapper.log`.
 *
 *          Exit status of the wrapper:
 *          - 0: the job ended and `exitcode` was written;
 *          - 2: invalid arguments;
 *          - 3: the job could not be started (no `identity`, no `exitcode`);
 *          - 4: `identity` could not be recorded; the job was killed;
 *          - 5: the job could not be waited for or ended in an unknown way (no `exitcode`);
 *          - 6: `exitcode` could not be written.
 */
#include "Peacock/AtomicFile.hpp"

#include <TK4CPP/Process.hpp>

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <string>
#include <vector>

namespace {

/// Interval at which the wrapper checks for a cancel request and for the job's end.
constexpr auto kPollInterval = std::chrono::milliseconds(200);

/// Name of the marker file that asks the wrapper to stop the job.
constexpr const char* kCancelMarker = "cancel_requested";

/**
 * @brief Parsed command line of the wrapper.
 */
struct Arguments {
    std::filesystem::path attemptDir;  ///< Directory of the attempt; required.
    std::filesystem::path workdir;     ///< Working directory of the job; defaults to attemptDir.
    std::string command;               ///< Program to run.
    std::vector<std::string> args;     ///< Arguments of the program.
};

/**
 * @brief Parses the command line.
 * @param argc Argument count.
 * @param argv Argument vector.
 * @param out Receives the parsed values on success.
 * @return true if the arguments are valid.
 */
bool parseArguments(int argc, char** argv, Arguments& out) {
    bool haveAttemptDir = false;
    int i = 1;
    for (; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--") {
            ++i;
            break;
        }
        if (i + 1 >= argc) {
            return false;
        }
        if (arg == "--attempt-dir") {
            out.attemptDir = argv[++i];
            haveAttemptDir = true;
        } else if (arg == "--workdir") {
            out.workdir = argv[++i];
        } else {
            return false;
        }
    }
    if (!haveAttemptDir || i >= argc) {
        return false;
    }
    out.command = argv[i++];
    for (; i < argc; ++i) {
        out.args.emplace_back(argv[i]);
    }
    return !out.command.empty();
}

/**
 * @brief Formats the content of the `identity` file.
 * @param identity Identity of the job process.
 * @return The line `v1 <pid> <starttime>` with a trailing newline.
 */
std::string identityLine(const TK4CPP::Process::ProcessIdentity& identity) {
    return "v1 " + std::to_string(identity.pid) + " " + std::to_string(identity.start_time) + "\n";
}

/**
 * @brief Formats the content of the `exitcode` file.
 * @param status Exit status of the job, already known to be Exited or Signaled.
 * @return The line `v1 <exitcode> <reason>` with a trailing newline.
 */
std::string exitLine(const TK4CPP::Process::ExitStatus& status) {
    const char* reason = "EXITED";
    if (status.killed_by_request) {
        reason = "KILLED_BY_REQUEST";
    } else if (status.kind == TK4CPP::Process::ExitStatus::Kind::Signaled) {
        reason = "SIGNALED";
    }
    return "v1 " + std::to_string(status.legacy_code()) + " " + reason + "\n";
}

}  // namespace

/**
 * @brief Runs one job and records its identity and exit status in the attempt directory.
 * @param argc Argument count.
 * @param argv Argument vector.
 * @return Exit status as listed in the file comment.
 */
int main(int argc, char** argv) {
    Arguments arguments;
    if (!parseArguments(argc, argv, arguments)) {
        std::fprintf(stderr,
                     "usage: %s --attempt-dir DIR [--workdir DIR] -- COMMAND [ARGS...]\n", argv[0]);
        return 2;
    }
    std::error_code ec;
    if (!std::filesystem::is_directory(arguments.attemptDir, ec)) {
        std::fprintf(stderr, "attempt directory not found: %s\n", arguments.attemptDir.c_str());
        return 2;
    }
    if (arguments.workdir.empty()) {
        arguments.workdir = arguments.attemptDir;
    }

    TK4CPP::Process::Options options;
    options.stdout_filepath = (arguments.attemptDir / "stdout.log").string();
    options.stderr_filepath = (arguments.attemptDir / "stderr.log").string();
    options.working_directory = arguments.workdir.string();

    TK4CPP::Process::Process job(arguments.command, arguments.args, options);
    if (auto started = job.start(); !started) {
        std::fprintf(stderr, "cannot start %s: %s\n", arguments.command.c_str(), started.error().message.c_str());
        return 3;
    }

    // The identity is recorded before anything else can happen to the job, so a
    // recovery after a crash always has a process to check.
    const auto identity = job.identity();
    if (!identity) {
        job.kill();
        (void)job.wait();
        std::fprintf(stderr, "identity of the job is not available on this platform\n");
        return 4;
    }
    if (auto written = peacock::writeFileAtomic(arguments.attemptDir / "identity", identityLine(*identity));
        !written) {
        job.kill();
        (void)job.wait();
        std::fprintf(stderr, "cannot write identity: %s\n", written.error().c_str());
        return 4;
    }

    bool cancelSent = false;
    while (!job.wait_for(kPollInterval)) {
        if (!cancelSent && std::filesystem::exists(arguments.attemptDir / kCancelMarker, ec)) {
            job.terminate();
            cancelSent = true;
        }
    }

    const auto status = job.wait();
    if (!status) {
        std::fprintf(stderr, "cannot read exit status: %s\n", status.error().message.c_str());
        return 5;
    }
    if (status->kind == TK4CPP::Process::ExitStatus::Kind::Unknown) {
        std::fprintf(stderr, "job ended in an unknown way; exitcode not written\n");
        return 5;
    }
    if (auto written = peacock::writeFileAtomic(arguments.attemptDir / "exitcode", exitLine(*status)); !written) {
        std::fprintf(stderr, "cannot write exitcode: %s\n", written.error().c_str());
        return 6;
    }
    return 0;
}
