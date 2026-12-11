/**
 * @file AtomicFile.hpp
 * @brief Atomic replacement of small text files, used for the wrapper's state files.
 */
#pragma once

#include <expected>
#include <filesystem>
#include <string>
#include <string_view>

namespace peacock {

/**
 * @brief Writes @p content to @p target so that a reader sees either the old file or the complete new one.
 * @details The content goes to `target + ".tmp"`, is flushed to disk with fsync(2), and is then renamed over
 *          @p target. The temporary file is removed on failure.
 * @param target Destination path. Its directory must exist.
 * @param content Bytes to write.
 * @return Nothing on success, or a human-readable error message.
 */
std::expected<void, std::string> writeFileAtomic(const std::filesystem::path& target, std::string_view content);

}  // namespace peacock
