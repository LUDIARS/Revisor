// Domain: persistent-review-state
// The Revisor state DB port (src/db-port.mjs, src/db-transaction-handle.mjs, src/sqlite-revisor-db.mjs).
//
// Callers pass SQL and values and get rows back:
//   query(sql, params)          rows
//   exec(sql, params)           { changes }
//   transaction(run, mode)      run(tx), committed when it returns and rolled back when it throws
//
// A native port is synchronous and used by one thread at a time, so the turn queue of the Node port
// reduces to one rule it keeps: while a transaction is open on a file, no port of that file may run SQL
// outside the transaction handle on the same thread (DbPortMisuseError). Between threads (each on a port
// of its own) and between processes SQLite's own write lock (BEGIN IMMEDIATE with a 60 s busy_timeout)
// serialises writers, as before.
#pragma once

#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

struct sqlite3;
struct sqlite3_stmt;

namespace revisor::store {

/** A BLOB value (bytes). */
struct Blob {
    std::string bytes;
    bool operator==(const Blob&) const = default;
};

/** One SQL value: NULL, INTEGER, REAL, TEXT or BLOB. */
using Value = std::variant<std::monostate, std::int64_t, double, std::string, Blob>;
using Params = std::vector<Value>;

/** A result row: the columns in SELECT order. */
class Row {
public:
    void add(std::string name, Value value) { columns_.emplace_back(std::move(name), std::move(value)); }
    [[nodiscard]] const std::vector<std::pair<std::string, Value>>& columns() const noexcept { return columns_; }
    /** The column's value; throws std::out_of_range when the row has no such column. */
    [[nodiscard]] const Value& at(std::string_view name) const;
    [[nodiscard]] bool is_null(std::string_view name) const;
    /** TEXT (or the text of another value: integers and reals as their decimal form). */
    [[nodiscard]] std::string text(std::string_view name) const;
    /** INTEGER (a REAL is truncated, TEXT parsed); 0 for NULL. */
    [[nodiscard]] std::int64_t integer(std::string_view name) const;

private:
    std::vector<std::pair<std::string, Value>> columns_;
};

struct ExecResult {
    std::int64_t changes = 0;
};

/** A misuse of the port (not an SQL failure). */
class DbPortMisuseError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

/** A transaction that broke the duration / idle limits; it has been rolled back. */
class TransactionLimitError : public std::runtime_error {
public:
    TransactionLimitError(const std::string& message, std::string reason, double elapsed_ms)
        : std::runtime_error(message), reason_(std::move(reason)), elapsed_ms_(elapsed_ms) {}
    [[nodiscard]] const std::string& reason() const noexcept { return reason_; }
    [[nodiscard]] double elapsed_ms() const noexcept { return elapsed_ms_; }

private:
    std::string reason_;
    double elapsed_ms_;
};

/** The handle of a transaction that has ended was used. */
class TransactionClosedError : public std::runtime_error {
public:
    TransactionClosedError()
        : std::runtime_error("The database transaction has already ended; its handle cannot be used any more.") {}
};

/** An error SQLite reported (message as sqlite3_errmsg gives it, primary result code). */
class SqliteError : public std::runtime_error {
public:
    SqliteError(const std::string& message, int code) : std::runtime_error(message), code_(code) {}
    [[nodiscard]] int code() const noexcept { return code_; }

private:
    int code_;
};

enum class TransactionMode { write, rows, read };
/** "write" / "rows" / "read". */
const char* mode_name(TransactionMode mode) noexcept;
/** Parses a mode name; throws js::ThrownError("TypeError", "Unknown transaction mode 'x'.") otherwise. */
TransactionMode parse_mode(std::string_view name);

struct TransactionLimits {
    double max_duration_ms = 30'000;
    double max_idle_ms = 10'000;
};

/** Milliseconds from an arbitrary origin; replaced in tests. */
using Clock = std::function<double()>;
Clock steady_clock_ms();

/** What both the port and a transaction handle offer. */
class Executor {
public:
    virtual ~Executor() = default;
    virtual std::vector<Row> query(std::string_view sql, const Params& params = {}) = 0;
    virtual ExecResult exec(std::string_view sql, const Params& params = {}) = 0;
    /** "sqlite". */
    [[nodiscard]] virtual const char* kind() const noexcept { return "sqlite"; }
};

/** The first row, or nullptr (`queryOne`). The rows vector keeps the row alive. */
std::unique_ptr<Row> query_one(Executor& db, std::string_view sql, const Params& params = {});

class Db;

/** The handle passed to a transaction's callback. */
class Tx final : public Executor {
public:
    std::vector<Row> query(std::string_view sql, const Params& params = {}) override;
    ExecResult exec(std::string_view sql, const Params& params = {}) override;
    [[nodiscard]] TransactionMode mode() const noexcept { return mode_; }

private:
    friend class Db;
    Tx(Db& db, TransactionMode mode, const TransactionLimits& limits, Clock clock);
    void check();
    Db& db_;
    TransactionMode mode_;
    TransactionLimits limits_;
    Clock clock_;
    double started_at_;
    double last_activity_at_;
    bool ended_ = false;
};

struct OpenOptions {
    bool read_only = false;
    TransactionLimits limits{};
    Clock clock{};
};

/**
 * The first `size` bytes of the file, or nullopt while this process has a port open on it. On POSIX, closing any
 * descriptor of a file drops every lock the process holds on it, SQLite's included: another process then takes itself
 * for the last user, deletes the WAL, and the open ports read "file is not a database".
 */
std::optional<std::string> read_header_unless_open(const std::string& path, std::size_t size);

/** The port over one SQLite connection. */
class Db final : public Executor {
public:
    /**
     * openSqliteRevisorDb: a writable port creates the directory and the file (owner-only mode when
     * new), sets busy_timeout before switching to WAL (retrying the switch while another process holds
     * the file), synchronous=NORMAL and the base schema. A read-only port touches nothing.
     */
    static std::unique_ptr<Db> open(const std::string& path, const OpenOptions& options = {});
    ~Db() override;
    Db(const Db&) = delete;
    Db& operator=(const Db&) = delete;

    std::vector<Row> query(std::string_view sql, const Params& params = {}) override;
    ExecResult exec(std::string_view sql, const Params& params = {}) override;

    /**
     * Runs `run(tx)` in one transaction (write / rows: BEGIN IMMEDIATE; read: BEGIN). Rolls back and
     * rethrows when run throws or the limits were broken; commits otherwise.
     */
    template <class Run>
    auto transaction(Run&& run, TransactionMode mode = TransactionMode::write) -> decltype(run(std::declval<Tx&>())) {
        Tx tx = begin(mode);
        using Result = decltype(run(tx));
        try {
            if constexpr (std::is_void_v<Result>) {
                run(tx);
                tx.check();
                finish(tx, true);
            } else {
                Result result = run(tx);
                tx.check();
                finish(tx, true);
                return result;
            }
        } catch (...) {
            finish(tx, false);
            throw;
        }
    }

    void close();
    [[nodiscard]] const std::string& path() const noexcept { return path_; }

private:
    friend class Tx;
    Db(sqlite3* handle, std::string path, std::string file_key, const OpenOptions& options);
    Tx begin(TransactionMode mode);
    void finish(Tx& tx, bool commit);
    void assert_outside_transaction(std::string_view operation) const;
    sqlite3_stmt* prepare(std::string_view sql);
    std::vector<Row> run_query(std::string_view sql, const Params& params);
    ExecResult run_exec(std::string_view sql, const Params& params);
    void exec_plain(const char* sql);

    sqlite3* handle_;
    std::string path_;
    std::string file_key_;
    TransactionLimits limits_;
    Clock clock_;
    bool closed_ = false;
    std::map<std::string, sqlite3_stmt*, std::less<>> statements_;
};

} // namespace revisor::store
