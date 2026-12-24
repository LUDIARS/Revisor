// Domain: persistent-review-state
// @spec SPEC-STATE-RETENTION-SWEEP
// The two file operations the worker log's retention needs beyond the standard library: the
// creation time and an append that creates the file for its owner only.
#pragma once

#include <optional>
#include <string>

namespace revisor::store {

struct LogFileInfo {
    double size = 0;
    /** Creation time in ms since the epoch; 0 where the file system does not keep one. */
    double birth_ms = 0;
    double modified_ms = 0;
};

/** nullopt when `path` cannot be read. */
std::optional<LogFileInfo> stat_log_file(const std::string& path);

/** Appends `text`, creating the file; `owner_only` gives a new file mode 0600 where files have modes. */
void append_log_text(const std::string& path, const std::string& text, bool owner_only);

} // namespace revisor::store
