// Domain: persistent-review-state
// @spec SPEC-STATE-RETENTION-SWEEP
#include "store/log_file.hpp"

#include "common/js_value.hpp"

#include <cstddef>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace revisor::store {
namespace {

/** `time` is a timespec or a statx_timestamp. */
template <typename Time>
double millis(const Time& time) {
    return static_cast<double>(time.tv_sec) * 1000.0 + static_cast<double>(time.tv_nsec) / 1e6;
}

} // namespace

std::optional<LogFileInfo> stat_log_file(const std::string& path) {
    LogFileInfo info;
#if defined(__linux__)
    struct statx sx {};
    if (::statx(AT_FDCWD, path.c_str(), 0, STATX_BASIC_STATS | STATX_BTIME, &sx) != 0) return std::nullopt;
    info.size = static_cast<double>(sx.stx_size);
    if ((sx.stx_mask & STATX_BTIME) != 0) info.birth_ms = millis(sx.stx_btime);
    info.modified_ms = millis(sx.stx_mtime);
#elif defined(__APPLE__)
    struct stat st {};
    if (::stat(path.c_str(), &st) != 0) return std::nullopt;
    info.size = static_cast<double>(st.st_size);
    info.birth_ms = millis(st.st_birthtimespec);
    info.modified_ms = millis(st.st_mtimespec);
#else
#error "Revisor runs on Windows, macOS and Linux only."
#endif
    return info;
}

void append_log_text(const std::string& path, const std::string& text, bool owner_only) {
    const int fd = ::open(path.c_str(), O_WRONLY | O_APPEND | O_CREAT, owner_only ? 0600 : 0666);
    if (fd < 0) throw js::ThrownError("Error", "ENOENT: no such file or directory, open '" + path + "'");
    std::size_t written = 0;
    while (written < text.size()) {
        const auto n = ::write(fd, text.data() + written, text.size() - written);
        if (n <= 0) break;
        written += static_cast<std::size_t>(n);
    }
    ::close(fd);
}

} // namespace revisor::store
