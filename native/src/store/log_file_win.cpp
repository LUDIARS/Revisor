// Domain: persistent-review-state
// @spec SPEC-STATE-RETENTION-SWEEP
#include "store/log_file.hpp"

#include "lapilli/fs.hpp"

#include <windows.h>

namespace revisor::store {
namespace {

double unix_millis(const FILETIME& time) {
    const auto ticks = (static_cast<unsigned long long>(time.dwHighDateTime) << 32) | time.dwLowDateTime;
    return static_cast<double>(ticks) / 10000.0 - 11644473600000.0;
}

} // namespace

std::optional<LogFileInfo> stat_log_file(const std::string& path) {
    WIN32_FILE_ATTRIBUTE_DATA data{};
    if (!GetFileAttributesExW(lapilli::fs::from_utf8(path).c_str(), GetFileExInfoStandard, &data)) return std::nullopt;
    LogFileInfo info;
    info.size = static_cast<double>((static_cast<unsigned long long>(data.nFileSizeHigh) << 32) | data.nFileSizeLow);
    info.birth_ms = unix_millis(data.ftCreationTime);
    info.modified_ms = unix_millis(data.ftLastWriteTime);
    return info;
}

void append_log_text(const std::string& path, const std::string& text, bool /*owner_only*/) {
    lapilli::fs::append_file(lapilli::fs::from_utf8(path), text, false);
}

} // namespace revisor::store
