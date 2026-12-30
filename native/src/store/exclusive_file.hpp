// Domain: persistent-review-state
// A file that one process holds: who has it may write what the file stands for. The operating system lets go of it when
// the process ends, however it ends, and nobody can take it away before that.
#pragma once

#include <memory>
#include <string>

struct sqlite3;

namespace revisor::store {

/**
 * The hold is SQLite's exclusive lock on a DB file that stays empty, which works alike on Windows and POSIX. Nothing but
 * this class may open the file: on POSIX, closing any descriptor of it would drop the lock.
 */
class ExclusiveFile {
public:
    /** Creates the file where there is none. Null when another holder has it; throws SqliteError for anything else. */
    static std::unique_ptr<ExclusiveFile> try_hold(const std::string& path);
    ~ExclusiveFile();
    ExclusiveFile(const ExclusiveFile&) = delete;
    ExclusiveFile& operator=(const ExclusiveFile&) = delete;

private:
    explicit ExclusiveFile(sqlite3* handle) : handle_(handle) {}
    sqlite3* handle_;
};

} // namespace revisor::store
