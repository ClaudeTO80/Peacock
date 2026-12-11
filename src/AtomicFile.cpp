/**
 * @file AtomicFile.cpp
 * @brief Implementation of peacock::writeFileAtomic().
 */
#include "Peacock/AtomicFile.hpp"

#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <system_error>
#include <unistd.h>

namespace peacock {

std::expected<void, std::string> writeFileAtomic(const std::filesystem::path& target, std::string_view content) {
    std::filesystem::path temporary = target;
    temporary += ".tmp";

    const int fd = ::open(temporary.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
        return std::unexpected(std::string("open failed: ") + std::strerror(errno));
    }

    auto fail = [&](const std::string& reason) {
        ::close(fd);
        ::unlink(temporary.c_str());
        return std::unexpected(reason);
    };

    std::size_t written = 0;
    while (written < content.size()) {
        const ssize_t n = ::write(fd, content.data() + written, content.size() - written);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return fail(std::string("write failed: ") + std::strerror(errno));
        }
        written += static_cast<std::size_t>(n);
    }

    if (::fsync(fd) != 0) {
        return fail(std::string("fsync failed: ") + std::strerror(errno));
    }
    if (::close(fd) != 0) {
        ::unlink(temporary.c_str());
        return std::unexpected(std::string("close failed: ") + std::strerror(errno));
    }

    std::error_code ec;
    std::filesystem::rename(temporary, target, ec);
    if (ec) {
        ::unlink(temporary.c_str());
        return std::unexpected("rename failed: " + ec.message());
    }
    return {};
}

}  // namespace peacock
