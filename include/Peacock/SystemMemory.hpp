/**
 * @file SystemMemory.hpp
 * @brief Reading of the physical memory figures used by the scheduler.
 */
#ifndef PEACOCK_SYSTEM_MEMORY_HPP
#define PEACOCK_SYSTEM_MEMORY_HPP

#include <cstdint>
#include <expected>
#include <string>

namespace peacock {

/// Physical memory figures, in MiB.
struct MemoryInfo {
    std::int64_t totalMb = 0;      ///< MemTotal.
    std::int64_t availableMb = 0;  ///< MemAvailable: memory that can be given to new work without swapping.
};

/**
 * @brief Reads MemTotal and MemAvailable from /proc/meminfo.
 * @return The figures, or a message if the file cannot be read or lacks either field.
 */
std::expected<MemoryInfo, std::string> readMemoryInfo();

/**
 * @brief Parses the text of a meminfo file. Exposed for tests.
 * @param text Content of /proc/meminfo.
 * @return The figures, or a message if either field is missing or malformed.
 */
std::expected<MemoryInfo, std::string> parseMemoryInfo(const std::string& text);

}  // namespace peacock

#endif  // PEACOCK_SYSTEM_MEMORY_HPP
