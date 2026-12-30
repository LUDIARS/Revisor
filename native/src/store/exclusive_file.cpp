// Domain: persistent-review-state
#include "store/exclusive_file.hpp"

#include "store/db_port.hpp"

#include <sqlite3.h>

namespace revisor::store {

std::unique_ptr<ExclusiveFile> ExclusiveFile::try_hold(const std::string& path) {
    sqlite3* handle = nullptr;
    int code = sqlite3_open_v2(path.c_str(), &handle, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX, nullptr);
    // Closes the handle on every way out but the last.
    std::unique_ptr<ExclusiveFile> file(new ExclusiveFile(handle));
    if (code == SQLITE_OK) code = sqlite3_exec(handle, "BEGIN EXCLUSIVE", nullptr, nullptr, nullptr);
    if (code == SQLITE_OK) return file;
    const int primary = code & 0xFF;
    if (primary == SQLITE_BUSY || primary == SQLITE_LOCKED) return nullptr;
    throw SqliteError(handle != nullptr ? sqlite3_errmsg(handle) : sqlite3_errstr(code), primary);
}

ExclusiveFile::~ExclusiveFile() { sqlite3_close_v2(handle_); }

} // namespace revisor::store
