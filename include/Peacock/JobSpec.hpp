/**
 * @file JobSpec.hpp
 * @brief Parsing of the body of `POST /runs/{attemptId}/start` into a concrete job.
 */
#pragma once

#include <expected>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace peacock {

/**
 * @brief A concrete command to run, with every template already expanded.
 */
struct JobSpec {
    std::string command;             ///< Program to run; looked up on PATH when it has no slash.
    std::vector<std::string> args;   ///< Arguments after the program name.
    std::string workdir;             ///< Absolute working directory; empty means the attempt directory.
};

/**
 * @brief Reason a start request was rejected.
 */
struct JobSpecError {
    std::string message;  ///< Human-readable, safe to return to the client.
};

/**
 * @brief Parses a start request body.
 * @details Two forms are accepted, and exactly one of them must be present:
 *          - direct: `{"command": "...", "args": [...], "workdir": "/abs/dir"}`;
 *          - template: `{"template": {"name": "...", "version": "...", "options": {...}, "inputArgs": [...]}}`.
 *
 *          A template is read from `<templatesDir>/<name>/<version>.json`, with the members `command`, `args`,
 *          `workdir` and `options` (default values of the declared options). Each `{key}` in `command`, `args` and
 *          `workdir` is replaced by the value of option `key`; the request's `options` override the defaults.
 *          A key that the template does not declare, or a placeholder without a declared option, is an error.
 *          `inputArgs` are appended to the expanded arguments without substitution.
 *          There is no escape for a literal `{` or `}` in templates.
 *
 *          Names of templates and versions use letters, digits, `.`, `_` and `-`, at most 64 characters, and
 *          may not start with `.`. Unknown members are rejected. `workdir`, when present, must be absolute; its
 *          existence is checked by the caller.
 * @param body Request body as received.
 * @param templatesDir Root directory of the templates.
 * @return The expanded job, or the reason it was rejected.
 */
std::expected<JobSpec, JobSpecError> parseJobRequest(std::string_view body, const std::filesystem::path& templatesDir);

}  // namespace peacock
