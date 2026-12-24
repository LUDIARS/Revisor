// Domain: service-quiz
#include "quiz/quiz_store.hpp"

#include "cli/file_lock.hpp"
#include "cli/push_guard.hpp"
#include "common/bytes.hpp"
#include "common/js_json.hpp"
#include "common/js_ops.hpp"
#include "store/revisor_db.hpp"

#include "lapilli/fs.hpp"

#include <sqlite3.h>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <stdexcept>

namespace revisor::quiz {

namespace {

namespace stdfs = std::filesystem;

constexpr double kDefaultListLimit = 30;
constexpr double kMaxListLimit = 200;

class QuizStoreError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

[[noreturn]] void fail(sqlite3* database, const std::string& what) {
    throw QuizStoreError(what + ": " + (database != nullptr ? sqlite3_errmsg(database) : "no database"));
}

void exec(sqlite3* database, const char* sql) {
    char* message = nullptr;
    if (sqlite3_exec(database, sql, nullptr, nullptr, &message) != SQLITE_OK) {
        const std::string text = message != nullptr ? message : "unknown error";
        sqlite3_free(message);
        throw QuizStoreError("quizzes.db: " + text);
    }
}

/** One prepared statement, finalized on scope exit. */
class Statement {
public:
    Statement(sqlite3* database, const char* sql) : database_(database) {
        if (sqlite3_prepare_v2(database, sql, -1, &statement_, nullptr) != SQLITE_OK) fail(database, "quizzes.db");
    }
    ~Statement() { sqlite3_finalize(statement_); }
    Statement(const Statement&) = delete;
    Statement& operator=(const Statement&) = delete;

    Statement& bind(int index, const std::string& text) {
        sqlite3_bind_text64(statement_, index, text.data(), text.size(), SQLITE_TRANSIENT, SQLITE_UTF8);
        return *this;
    }
    Statement& bind(int index, long long number) {
        sqlite3_bind_int64(statement_, index, number);
        return *this;
    }
    /** True while a row is available. */
    bool step() {
        const int rc = sqlite3_step(statement_);
        if (rc == SQLITE_ROW) return true;
        if (rc == SQLITE_DONE) return false;
        fail(database_, "quizzes.db");
    }
    std::string text(int column) {
        const auto* bytes = js::as_chars(sqlite3_column_text(statement_, column));
        return bytes != nullptr ? std::string(bytes, static_cast<std::size_t>(sqlite3_column_bytes(statement_, column)))
                                : std::string();
    }
    long long integer(int column) { return sqlite3_column_int64(statement_, column); }

private:
    sqlite3* database_;
    sqlite3_stmt* statement_ = nullptr;
};

std::string text_of(const Json& value, const char* key) { return js::to_string(js::get(&value, key)); }

Json records(Statement& statement) {
    Json out = Json::array();
    while (statement.step()) out.push_back(js::parse_json(statement.text(0)));
    return out;
}

} // namespace

std::string resolve_quiz_db_path(const cli::Env& env) {
    const stdfs::path anchor = lapilli::fs::from_utf8(store::resolve_state_anchor_path(env));
    return lapilli::fs::to_utf8(anchor.parent_path() / kQuizDbFile);
}

QuizStore::QuizStore(QuizStoreOptions options) : options_(std::move(options)) {
    if (!options_.now) options_.now = [] { return cli::now_iso(); };
    if (!options_.create_id) options_.create_id = [] { return cli::new_random_uuid(); };
}

QuizStore::~QuizStore() { close(); }

void QuizStore::close() {
    std::lock_guard lock(mutex_);
    if (database_ != nullptr) sqlite3_close(database_);
    database_ = nullptr;
}

sqlite3* QuizStore::db() {
    if (database_ != nullptr) return database_;
    const stdfs::path file = lapilli::fs::from_utf8(options_.path);
    std::error_code ignored;
    if (file.has_parent_path()) stdfs::create_directories(file.parent_path(), ignored);
    sqlite3* database = nullptr;
    if (sqlite3_open_v2(options_.path.c_str(), &database, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX,
                        nullptr)
        != SQLITE_OK) {
        const std::string message = database != nullptr ? sqlite3_errmsg(database) : "out of memory";
        sqlite3_close(database);
        throw QuizStoreError("Cannot open " + options_.path + ": " + message);
    }
    try {
        exec(database, "PRAGMA busy_timeout = 60000");
        exec(database, "PRAGMA journal_mode = WAL");
        exec(database, R"(
    CREATE TABLE IF NOT EXISTS quizzes (
      id TEXT PRIMARY KEY,
      kind TEXT NOT NULL,
      created_at TEXT NOT NULL,
      record TEXT NOT NULL
    );
    CREATE INDEX IF NOT EXISTS quizzes_created ON quizzes (created_at);
    CREATE TABLE IF NOT EXISTS quiz_attempts (
      id TEXT PRIMARY KEY,
      quiz_id TEXT NOT NULL,
      respondent TEXT NOT NULL,
      created_at TEXT NOT NULL,
      record TEXT NOT NULL
    );
    CREATE INDEX IF NOT EXISTS quiz_attempts_quiz ON quiz_attempts (quiz_id, created_at);
  )");
    } catch (...) {
        sqlite3_close(database);
        throw;
    }
    database_ = database;
    return database_;
}

template <typename Work>
auto QuizStore::immediate(Work&& work) {
    sqlite3* database = db();
    exec(database, "BEGIN IMMEDIATE");
    try {
        auto result = work(database);
        exec(database, "COMMIT");
        return result;
    } catch (...) {
        try {
            exec(database, "ROLLBACK");
        } catch (...) {
            // The original error matters.
        }
        throw;
    }
}

Json QuizStore::get_locked(const std::string& id) {
    Statement statement(db(), "SELECT record FROM quizzes WHERE id = ?");
    statement.bind(1, id);
    return statement.step() ? js::parse_json(statement.text(0)) : Json(nullptr);
}

Json QuizStore::get(const std::string& id) {
    std::lock_guard lock(mutex_);
    return get_locked(id);
}

std::set<std::string> QuizStore::list_ids() {
    std::lock_guard lock(mutex_);
    Statement statement(db(), "SELECT id FROM quizzes");
    std::set<std::string> ids;
    while (statement.step()) ids.insert(statement.text(0));
    return ids;
}

Json QuizStore::list(const std::optional<std::string>& kind, const Json* limit) {
    std::lock_guard lock(mutex_);
    double requested = kDefaultListLimit;
    if (limit != nullptr && limit->is_number()) {
        const double number = limit->get<double>();
        if (std::isfinite(number) && std::floor(number) == number) requested = number;
    }
    const auto bounded = static_cast<long long>(std::max(1.0, std::min(kMaxListLimit, requested)));
    if (kind && !kind->empty()) {
        Statement statement(db(), "SELECT record FROM quizzes WHERE kind = ? ORDER BY created_at DESC LIMIT ?");
        statement.bind(1, *kind).bind(2, bounded);
        return records(statement);
    }
    Statement statement(db(), "SELECT record FROM quizzes ORDER BY created_at DESC LIMIT ?");
    statement.bind(1, bounded);
    return records(statement);
}

CreateResult QuizStore::create_if_absent(const Json& fields) {
    std::lock_guard lock(mutex_);
    return immediate([&](sqlite3* database) {
        Json existing = get_locked(text_of(fields, "id"));
        if (!existing.is_null()) return CreateResult{false, std::move(existing)};
        Json quiz = Json::object();
        quiz["status"] = "pending";
        quiz["attempts"] = 0;
        quiz["failure"] = nullptr;
        quiz["questions"] = Json::array();
        js::spread_into(quiz, fields);
        quiz["createdAt"] = options_.now();
        quiz["updatedAt"] = options_.now();
        Statement statement(database, "INSERT INTO quizzes (id, kind, created_at, record) VALUES (?, ?, ?, ?)");
        statement.bind(1, text_of(quiz, "id"))
            .bind(2, text_of(quiz, "kind"))
            .bind(3, text_of(quiz, "createdAt"))
            .bind(4, lapilli::json::stringify(quiz));
        statement.step();
        return CreateResult{true, std::move(quiz)};
    });
}

Json QuizStore::update(const std::string& id, const std::function<Json(const Json& current)>& patch_of) {
    std::lock_guard lock(mutex_);
    return immediate([&](sqlite3* database) -> Json {
        Json current = get_locked(id);
        if (current.is_null()) return nullptr;
        const Json patch = patch_of(current);
        if (!js::truthy(&patch)) return current;
        Json next = js::spread_copy(current);
        js::spread_into(next, patch);
        next["updatedAt"] = options_.now();
        Statement statement(database, "UPDATE quizzes SET record = ? WHERE id = ?");
        statement.bind(1, lapilli::json::stringify(next)).bind(2, id);
        statement.step();
        return next;
    });
}

Json QuizStore::add_attempt(const std::string& quiz_id, const std::string& respondent, const Json& answers,
                            const Json& score) {
    std::lock_guard lock(mutex_);
    return immediate([&](sqlite3* database) {
        Statement count(database, "SELECT COUNT(*) AS count FROM quiz_attempts WHERE quiz_id = ? AND respondent = ?");
        count.bind(1, quiz_id).bind(2, respondent);
        const long long previous = count.step() ? count.integer(0) : 0;
        Json attempt = Json::object();
        attempt["id"] = options_.create_id();
        attempt["quizId"] = quiz_id;
        attempt["respondent"] = respondent;
        attempt["answers"] = answers;
        attempt["correct"] = *js::get(&score, "correct");
        attempt["total"] = *js::get(&score, "total");
        attempt["byCategory"] = *js::get(&score, "byCategory");
        attempt["retake"] = previous > 0;
        attempt["createdAt"] = options_.now();
        Statement insert(database,
                         "INSERT INTO quiz_attempts (id, quiz_id, respondent, created_at, record) VALUES (?, ?, ?, ?, ?)");
        insert.bind(1, text_of(attempt, "id"))
            .bind(2, quiz_id)
            .bind(3, respondent)
            .bind(4, text_of(attempt, "createdAt"))
            .bind(5, lapilli::json::stringify(attempt));
        insert.step();
        return attempt;
    });
}

Json QuizStore::list_attempts(const std::string& quiz_id) {
    std::lock_guard lock(mutex_);
    Statement statement(db(), "SELECT record FROM quiz_attempts WHERE quiz_id = ? ORDER BY created_at ASC");
    statement.bind(1, quiz_id);
    return records(statement);
}

} // namespace revisor::quiz
