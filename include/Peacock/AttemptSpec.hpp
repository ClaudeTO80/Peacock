/**
 * @file AttemptSpec.hpp
 * @brief The admitted job of an attempt, persisted as `attempt.json` in the attempt directory.
 *
 * The file is written at admission, before the attempt is shown as QUEUED, so a queued
 * attempt survives an agent restart and can be launched later without the client resending it.
 */
#ifndef PEACOCK_ATTEMPT_SPEC_HPP
#define PEACOCK_ATTEMPT_SPEC_HPP

#include "Peacock/JobSpec.hpp"

#include <cstdint>
#include <expected>
#include <string>
#include <string_view>

namespace peacock {

/// Name of the file that holds the AttemptSpec, inside the attempt directory.
inline constexpr const char* kAttemptSpecFile = "attempt.json";

/// What a queued attempt will run, and the data the scheduler needs to pick it.
struct AttemptSpec {
    JobSpec job;                    ///< Expanded command, arguments and working directory.
    std::int64_t submittedAtMs = 0; ///< Admission time, milliseconds since the Unix epoch.
};

/**
 * @brief Serializes an AttemptSpec as a JSON object.
 * @param spec The spec to store.
 * @return The JSON text.
 */
std::string serializeAttemptSpec(const AttemptSpec& spec);

/**
 * @brief Parses the text written by serializeAttemptSpec().
 * @param text JSON text.
 * @return The spec, or a message if the text is not a valid attempt spec.
 */
std::expected<AttemptSpec, std::string> parseAttemptSpec(std::string_view text);

}  // namespace peacock

#endif  // PEACOCK_ATTEMPT_SPEC_HPP
