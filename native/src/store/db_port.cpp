// Domain: persistent-review-state
#include "store/db_port.hpp"

#include "common/bytes.hpp"
#include "common/js_value.hpp"
#include "common/node_process.hpp"
#include "common/numbers.hpp"

#include "lapilli/fs.hpp"

#include <mutex>
#include <map>
#include <fstream>
#include <sqlite3.h>

#include <cmath>
#include <filesystem>
#include <set>
#include <thread>

namespace revisor::store {

namespace {

// busy_timeout keeps the old file lock's 60 s wait.
constexpr int kBusyTimeoutMs = 60'000;
constexpr std::size_t kStatementCacheLimit = 256;
constexpr int kWalSwitchAttempts = 50;
constexpr int kWalSwitchDelayMs = 20;

const char* const kBaseSchema[] = {
    "CREATE TABLE IF NOT EXISTS meta (key TEXT PRIMARY KEY, value TEXT NOT NULL)",
    "CREATE TABLE IF NOT EXISTS repositories (id TEXT PRIMARY KEY, record TEXT NOT NULL)",
    "CREATE TABLE IF NOT EXISTS pull_requests (id TEXT PRIMARY KEY, record TEXT NOT NULL)",
    "CREATE TABLE IF NOT EXISTS pull_request_anatomia (id TEXT PRIMARY KEY, record TEXT NOT NULL)",
    "CREATE TABLE IF NOT EXISTS pull_request_review_reports (id TEXT PRIMARY KEY, record TEXT NOT NULL)",
    "CREATE TABLE IF NOT EXISTS jobs (id TEXT PRIMARY KEY, record TEXT NOT NULL)",
    "CREATE TABLE IF NOT EXISTS pull_request_blobs (\n"
    "    pull_request_id TEXT NOT NULL,\n"
    "    kind TEXT NOT NULL CHECK (kind IN ('anatomia', 'review_report')),\n"
    "    attempt_id TEXT,\n"
    "    encoding TEXT NOT NULL CHECK (encoding = 'gzip'),\n"
    "    sha256 TEXT NOT NULL,\n"
    "    raw_bytes INTEGER NOT NULL,\n"
    "    stored_bytes INTEGER NOT NULL,\n"
    "    body BLOB NOT NULL,\n"
    "    updated_at TEXT NOT NULL,\n"
    "    PRIMARY KEY (pull_request_id, kind)\n"
    "  )",
};

// Files with a transaction open on this thread (see the header).
std::set<std::string, std::less<>>& open_transactions() {
    thread_local std::set<std::string, std::less<>> files;
    return files;
}

std::string file_key_of(const std::string& path) {
    std::error_code code;
    auto native = lapilli::fs::from_utf8(path);
    auto absolute = std::filesystem::absolute(native, code);
    if (code) absolute = native;
    std::string key = lapilli::fs::to_utf8(absolute.lexically_normal());
    if (node_process::is_windows()) {
        for (char& c : key)
            if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + 32);
    }
    return key;
}

/** The ports of this process by file. */
struct OpenFiles {
    std::mutex mutex;
    std::map<std::string, int, std::less<>> ports;
};

OpenFiles& open_files() {
    static OpenFiles files;
    return files;
}

void count_port(const std::string& file_key, int change) {
    OpenFiles& files = open_files();
    const std::lock_guard lock(files.mutex);
    if ((files.ports[file_key] += change) == 0) files.ports.erase(file_key);
}

/** Counts a port from before SQLite opens the file; a port that did not open is not counted. */
class CountedOpen {
public:
    explicit CountedOpen(std::string file_key) : file_key_(std::move(file_key)) { count_port(file_key_, 1); }
    ~CountedOpen() { if (!kept_) count_port(file_key_, -1); }
    CountedOpen(const CountedOpen&) = delete;
    CountedOpen& operator=(const CountedOpen&) = delete;
    void keep() { kept_ = true; }

private:
    std::string file_key_;
    bool kept_ = false;
};

[[noreturn]] void throw_sqlite(sqlite3* handle, int code) {
    throw SqliteError(handle != nullptr ? sqlite3_errmsg(handle) : sqlite3_errstr(code), code & 0xFF);
}

bool is_busy(int code) { return (code & 0xFF) == SQLITE_BUSY; }

std::string value_text(const Value& value) {
    if (std::holds_alternative<std::string>(value)) return std::get<std::string>(value);
    if (std::holds_alternative<std::int64_t>(value)) return std::to_string(std::get<std::int64_t>(value));
    if (std::holds_alternative<double>(value)) return js::number(std::get<double>(value)).dump();
    if (std::holds_alternative<Blob>(value)) return std::get<Blob>(value).bytes;
    return {};
}

} // namespace

const char* mode_name(TransactionMode mode) noexcept {
    switch (mode) {
    case TransactionMode::write: return "write";
    case TransactionMode::rows: return "rows";
    case TransactionMode::read: return "read";
    }
    return "write";
}

TransactionMode parse_mode(std::string_view name) {
    if (name == "write") return TransactionMode::write;
    if (name == "rows") return TransactionMode::rows;
    if (name == "read") return TransactionMode::read;
    throw js::ThrownError("TypeError", "Unknown transaction mode '" + std::string(name) + "'.");
}

Clock steady_clock_ms() {
    return [] {
        return static_cast<double>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                       std::chrono::steady_clock::now().time_since_epoch())
                                       .count());
    };
}

const Value& Row::at(std::string_view name) const {
    for (const auto& [column, value] : columns_)
        if (column == name) return value;
    throw std::out_of_range("The row has no column '" + std::string(name) + "'.");
}

bool Row::is_null(std::string_view name) const { return std::holds_alternative<std::monostate>(at(name)); }

std::string Row::text(std::string_view name) const { return value_text(at(name)); }

std::int64_t Row::integer(std::string_view name) const {
    const Value& value = at(name);
    if (std::holds_alternative<std::int64_t>(value)) return std::get<std::int64_t>(value);
    if (std::holds_alternative<double>(value)) return static_cast<std::int64_t>(std::get<double>(value));
    if (std::holds_alternative<std::string>(value)) {
        return js::parse_leading_integer<std::int64_t>(std::get<std::string>(value)).value_or(0);
    }
    return 0;
}

std::unique_ptr<Row> query_one(Executor& db, std::string_view sql, const Params& params) {
    auto rows = db.query(sql, params);
    if (rows.empty()) return nullptr;
    return std::make_unique<Row>(std::move(rows.front()));
}

// --- Tx -------------------------------------------------------------------------------------------

Tx::Tx(Db& db, TransactionMode mode, const TransactionLimits& limits, Clock clock)
    : db_(db), mode_(mode), limits_(limits), clock_(std::move(clock)) {
    started_at_ = clock_();
    last_activity_at_ = started_at_;
}

void Tx::check() {
    if (ended_) throw TransactionClosedError();
    const double now = clock_();
    const double elapsed = now - started_at_;
    auto format = [](double ms) { return js::number(ms).dump(); };
    if (elapsed > limits_.max_duration_ms) {
        throw TransactionLimitError("The database transaction ran for " + format(elapsed) + "ms, over the "
                                        + format(limits_.max_duration_ms)
                                        + "ms limit. Split the work into smaller transactions.",
                                    "duration", elapsed);
    }
    const double idle = now - last_activity_at_;
    if (idle > limits_.max_idle_ms) {
        throw TransactionLimitError("The database transaction waited " + format(idle)
                                        + "ms between operations, over the " + format(limits_.max_idle_ms)
                                        + "ms limit. Do not wait for anything but the database inside a transaction.",
                                    "idle", elapsed);
    }
}

std::vector<Row> Tx::query(std::string_view sql, const Params& params) {
    check();
    try {
        auto rows = db_.run_query(sql, params);
        last_activity_at_ = clock_();
        return rows;
    } catch (...) {
        last_activity_at_ = clock_();
        throw;
    }
}

ExecResult Tx::exec(std::string_view sql, const Params& params) {
    check();
    try {
        auto result = db_.run_exec(sql, params);
        last_activity_at_ = clock_();
        return result;
    } catch (...) {
        last_activity_at_ = clock_();
        throw;
    }
}

// --- Db -------------------------------------------------------------------------------------------

std::optional<std::string> read_header_unless_open(const std::string& path, std::size_t size) {
    OpenFiles& files = open_files();
    const std::lock_guard lock(files.mutex);
    if (files.ports.contains(file_key_of(path))) return std::nullopt;
    std::ifstream in(lapilli::fs::from_utf8(path), std::ios::binary);
    std::string header(size, '\0');
    in.read(header.data(), static_cast<std::streamsize>(size));
    header.resize(static_cast<std::size_t>(in.gcount()));
    return header;
}

std::unique_ptr<Db> Db::open(const std::string& path, const OpenOptions& options) {
    sqlite3* handle = nullptr;
    CountedOpen counted(file_key_of(path));
    const auto native = lapilli::fs::from_utf8(path);
    if (options.read_only) {
        const int code = sqlite3_open_v2(path.c_str(), &handle, SQLITE_OPEN_READONLY | SQLITE_OPEN_FULLMUTEX, nullptr);
        if (code != SQLITE_OK) {
            const std::string message = handle != nullptr ? sqlite3_errmsg(handle) : sqlite3_errstr(code);
            sqlite3_close_v2(handle);
            throw SqliteError(message, code & 0xFF);
        }
        std::unique_ptr<Db> db(new Db(handle, path, file_key_of(path), options));
        counted.keep(); // Db::close counts it out
        return db;
    }
    std::error_code ignored;
    if (native.has_parent_path()) std::filesystem::create_directories(native.parent_path(), ignored);
    const bool is_new = !std::filesystem::exists(native, ignored);
    const int code = sqlite3_open_v2(path.c_str(), &handle,
                                     SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX, nullptr);
    if (code != SQLITE_OK) {
        const std::string message = handle != nullptr ? sqlite3_errmsg(handle) : sqlite3_errstr(code);
        sqlite3_close_v2(handle);
        throw SqliteError(message, code & 0xFF);
    }
    std::unique_ptr<Db> db(new Db(handle, path, file_key_of(path), options));
    counted.keep(); // Db::close counts it out
    db->exec_plain(("PRAGMA busy_timeout = " + std::to_string(kBusyTimeoutMs)).c_str());
    for (int attempt = 1;; ++attempt) {
        try {
            db->exec_plain("PRAGMA journal_mode = WAL");
            break;
        } catch (const SqliteError& error) {
            if (attempt >= kWalSwitchAttempts || !is_busy(error.code())) throw;
            std::this_thread::sleep_for(std::chrono::milliseconds(kWalSwitchDelayMs));
        }
    }
    db->exec_plain("PRAGMA synchronous = NORMAL");
    for (const char* statement : kBaseSchema) db->exec_plain(statement);
    if (is_new && !node_process::is_windows()) {
        using std::filesystem::perms;
        for (const std::string& file : {path, path + "-wal", path + "-shm"}) {
            const std::filesystem::path native_file = lapilli::fs::from_utf8(file);
            if (!std::filesystem::exists(native_file, ignored)) continue;
            std::filesystem::permissions(native_file, perms::owner_read | perms::owner_write, ignored);
        }
    }
    return db;
}

Db::Db(sqlite3* handle, std::string path, std::string file_key, const OpenOptions& options)
    : handle_(handle), path_(std::move(path)), file_key_(std::move(file_key)), limits_(options.limits),
      clock_(options.clock ? options.clock : steady_clock_ms()) {}

Db::~Db() { close(); }

void Db::close() {
    if (closed_) return;
    closed_ = true;
    for (auto& [sql, statement] : statements_) sqlite3_finalize(statement);
    statements_.clear();
    sqlite3_close_v2(handle_);
    handle_ = nullptr;
    count_port(file_key_, -1);
}

void Db::assert_outside_transaction(std::string_view operation) const {
    if (closed_) throw DbPortMisuseError("The Revisor database is closed; cannot " + std::string(operation) + ".");
    if (open_transactions().contains(file_key_)) {
        throw DbPortMisuseError("Cannot " + std::string(operation)
                                + " on the database while a transaction is open;"
                                  " use the transaction handle passed to the callback.");
    }
}

std::vector<Row> Db::query(std::string_view sql, const Params& params) {
    assert_outside_transaction("query");
    return run_query(sql, params);
}

ExecResult Db::exec(std::string_view sql, const Params& params) {
    assert_outside_transaction("exec");
    return run_exec(sql, params);
}

Tx Db::begin(TransactionMode mode) {
    assert_outside_transaction("open a nested transaction");
    exec_plain(mode == TransactionMode::read ? "BEGIN" : "BEGIN IMMEDIATE");
    open_transactions().insert(file_key_);
    return Tx(*this, mode, limits_, clock_);
}

void Db::finish(Tx& tx, bool commit) {
    if (tx.ended_) return;
    tx.ended_ = true;
    open_transactions().erase(file_key_);
    if (commit) {
        try {
            exec_plain("COMMIT");
            return;
        } catch (...) {
            if (sqlite3_get_autocommit(handle_) == 0) sqlite3_exec(handle_, "ROLLBACK", nullptr, nullptr, nullptr);
            throw;
        }
    }
    // BEGIN may itself have failed or SQLite may have rolled back already; the original error wins.
    if (sqlite3_get_autocommit(handle_) == 0) sqlite3_exec(handle_, "ROLLBACK", nullptr, nullptr, nullptr);
}

void Db::exec_plain(const char* sql) {
    char* message = nullptr;
    const int code = sqlite3_exec(handle_, sql, nullptr, nullptr, &message);
    if (code != SQLITE_OK) {
        std::string text = message != nullptr ? message : sqlite3_errmsg(handle_);
        sqlite3_free(message);
        throw SqliteError(text, code & 0xFF);
    }
}

sqlite3_stmt* Db::prepare(std::string_view sql) {
    if (auto found = statements_.find(sql); found != statements_.end()) return found->second;
    if (statements_.size() >= kStatementCacheLimit) {
        for (auto& [text, statement] : statements_) sqlite3_finalize(statement);
        statements_.clear();
    }
    sqlite3_stmt* statement = nullptr;
    const int code = sqlite3_prepare_v2(handle_, sql.data(), js::narrow<int>(sql.size()), &statement, nullptr);
    if (code != SQLITE_OK) throw_sqlite(handle_, code);
    statements_.emplace(std::string(sql), statement);
    return statement;
}

namespace {

void bind_all(sqlite3* handle, sqlite3_stmt* statement, const Params& params) {
    sqlite3_reset(statement);
    sqlite3_clear_bindings(statement);
    for (std::size_t i = 0; i < params.size(); ++i) {
        const int index = static_cast<int>(i + 1);
        const Value& value = params[i];
        int code = SQLITE_OK;
        if (std::holds_alternative<std::monostate>(value)) code = sqlite3_bind_null(statement, index);
        else if (std::holds_alternative<std::int64_t>(value))
            code = sqlite3_bind_int64(statement, index, std::get<std::int64_t>(value));
        else if (std::holds_alternative<double>(value))
            code = sqlite3_bind_double(statement, index, std::get<double>(value));
        else if (std::holds_alternative<std::string>(value)) {
            const auto& text = std::get<std::string>(value);
            code = sqlite3_bind_text64(statement, index, text.data(), text.size(), SQLITE_TRANSIENT, SQLITE_UTF8);
        } else {
            const auto& bytes = std::get<Blob>(value).bytes;
            code = sqlite3_bind_blob64(statement, index, bytes.data(), bytes.size(), SQLITE_TRANSIENT);
        }
        if (code != SQLITE_OK) throw_sqlite(handle, code);
    }
}

Value column_value(sqlite3_stmt* statement, int index) {
    switch (sqlite3_column_type(statement, index)) {
    case SQLITE_INTEGER: return Value(static_cast<std::int64_t>(sqlite3_column_int64(statement, index)));
    case SQLITE_FLOAT: return Value(sqlite3_column_double(statement, index));
    case SQLITE_TEXT: {
        const auto* text = js::as_chars(sqlite3_column_text(statement, index));
        return Value(std::string(text != nullptr ? text : "", static_cast<std::size_t>(sqlite3_column_bytes(statement, index))));
    }
    case SQLITE_BLOB: {
        const auto* bytes = static_cast<const char*>(sqlite3_column_blob(statement, index));
        return Value(Blob{std::string(bytes != nullptr ? bytes : "", static_cast<std::size_t>(sqlite3_column_bytes(statement, index)))});
    }
    default: return Value(std::monostate{});
    }
}

} // namespace

std::vector<Row> Db::run_query(std::string_view sql, const Params& params) {
    sqlite3_stmt* statement = prepare(sql);
    bind_all(handle_, statement, params);
    std::vector<Row> rows;
    const int columns = sqlite3_column_count(statement);
    for (;;) {
        const int code = sqlite3_step(statement);
        if (code == SQLITE_DONE) break;
        if (code != SQLITE_ROW) {
            sqlite3_reset(statement);
            throw_sqlite(handle_, code);
        }
        Row row;
        for (int i = 0; i < columns; ++i) row.add(sqlite3_column_name(statement, i), column_value(statement, i));
        rows.push_back(std::move(row));
    }
    sqlite3_reset(statement);
    return rows;
}

ExecResult Db::run_exec(std::string_view sql, const Params& params) {
    sqlite3_stmt* statement = prepare(sql);
    bind_all(handle_, statement, params);
    for (;;) {
        const int code = sqlite3_step(statement);
        if (code == SQLITE_DONE) break;
        if (code == SQLITE_ROW) continue;
        sqlite3_reset(statement);
        throw_sqlite(handle_, code);
    }
    sqlite3_reset(statement);
    return {static_cast<std::int64_t>(sqlite3_changes64(handle_))};
}

} // namespace revisor::store
