/**
 * @file JobSpec.hpp
 * @brief Parsing of the body of `POST /runs/{attemptId}/start` into a concrete job.
 */
#pragma once

#include <cstdint>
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
    std::int64_t ramMb = 0;          ///< Memory the job is expected to need, in MiB (template `ramMb`, required).
    std::int64_t priority = 0;       ///< Base priority of the job (template `priority`, default 0).
    std::string requiredOs;          ///< Operating system a machine must have (template `requirements.os`); empty: any.
    std::vector<std::string> requiredTags;  ///< Tags a machine must have (template `requirements.tags`). Dispatcher only:
                                            ///< serializeDispatchSpec does not send them to the agent.
};

/**
 * @brief Reason a start request was rejected.
 */
struct JobSpecError {
    std::string message;  ///< Human-readable, safe to return to the client.
};

/**
 * @brief Parses a start request body.
 * @details The only accepted form is a template reference:
 *          `{"template": {"name": "...", "version": "...", "options": {...}, "inputArgs": [...]}}`.
 *          Direct commands are rejected: every program that can run on the machine comes from a template file.
 *
 *          The template is read from `<templatesDir>/<name>/<version>.json`, with the members `command`, `args`,
 *          `ramMb` (required positive integer, MiB), `priority` (optional integer, default 0), `workdir` (optional, absolute), `options` (default values of the declared options) and `allowInputArgs`
 *          (boolean, default false). Each `{key}` in `args` is replaced by the value of option `key`; the request's
 *          `options` override the defaults, and only declared options may be given. Placeholders are not allowed in
 *          `command` or `workdir`, so a request cannot choose the program or the directory.
 *          Option values, and each `inputArgs` element, may not start with `-` and may not contain NUL.
 *          `inputArgs` is accepted only when the template sets `allowInputArgs`; the elements are appended to the
 *          expanded arguments without substitution. In a template, `{key}` is a placeholder; `{{` and `}}` are
 *          literal `{` and `}`; a lone `}` is an error.
 *
 *          Names of templates and versions use letters, digits, `.`, `_` and `-`, at most 64 characters, and
 *          may not start with `.`. Unknown members are rejected at both levels.
 * @param body Request body as received.
 * @param templatesDir Root directory of the templates.
 * @return The expanded job, or the reason it was rejected.
 */
std::expected<JobSpec, JobSpecError> parseJobRequest(std::string_view body, const std::filesystem::path& templatesDir);

/**
 * @brief Parses the body of the agent's start request: an already expanded job.
 * @details The central dispatcher expands the template and sends the result, so the agent never reads a
 *          template. The body is `{"command": "...", "args": [...], "workdir": "...", "ramMb": N, "priority": N}`:
 *          `command` and `ramMb` are required, `args` defaults to empty, `workdir` to the attempt directory
 *          (empty), `priority` to 0. Unknown members are rejected. The same limits as a template apply:
 *          `ramMb` in 1..1 TiB, `priority` in -1000..1000, `workdir` absolute when given.
 * @param body Request body as received.
 * @return The job, or the reason it was rejected.
 */
std::expected<JobSpec, JobSpecError> parseDispatchSpec(std::string_view body);

/**
 * @brief Serializes a job as the body of the agent's start request (see parseDispatchSpec()).
 * @param job Job to send.
 * @return The JSON text.
 */
std::string serializeDispatchSpec(const JobSpec& job);

}  // namespace peacock
