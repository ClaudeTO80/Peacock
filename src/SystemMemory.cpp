/**
 * @file SystemMemory.cpp
 * @brief Implementation of peacock::readMemoryInfo() and parseMemoryInfo().
 */
#include "Peacock/SystemMemory.hpp"

#include <fstream>
#include <sstream>

namespace peacock {

namespace {

/**
 * @brief Finds `<key>: <number> kB` and returns the value in MiB.
 */
std::expected<std::int64_t, std::string> findKiB(const std::string& text, const std::string& key) {
    std::istringstream lines(text);
    std::string line;
    while (std::getline(lines, line)) {
        if (line.rfind(key + ":", 0) != 0) {
            continue;
        }
        std::istringstream fields(line.substr(key.size() + 1));
        std::int64_t kib = 0;
        std::string unit;
        if (!(fields >> kib >> unit) || unit != "kB" || kib < 0) {
            return std::unexpected("malformed " + key + " line in meminfo");
        }
        return kib / 1024;
    }
    return std::unexpected("missing " + key + " in meminfo");
}

}  // namespace

std::expected<MemoryInfo, std::string> parseMemoryInfo(const std::string& text) {
    const auto total = findKiB(text, "MemTotal");
    if (!total) {
        return std::unexpected(total.error());
    }
    const auto available = findKiB(text, "MemAvailable");
    if (!available) {
        return std::unexpected(available.error());
    }
    return MemoryInfo{*total, *available};
}

std::expected<MemoryInfo, std::string> readMemoryInfo() {
    std::ifstream in("/proc/meminfo");
    if (!in) {
        return std::unexpected("cannot read /proc/meminfo");
    }
    std::ostringstream text;
    text << in.rdbuf();
    return parseMemoryInfo(text.str());
}

}  // namespace peacock
