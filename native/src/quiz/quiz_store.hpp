// Domain: service-quiz
// The quiz and attempt records (src/quiz-store.mjs): their own SQLite file, quizzes.db beside the
// state anchor, so that a broken quiz store never reaches review or merge. The schema and the
// stored JSON are the Node store's, so either implementation reads the other's file.
#pragma once

#include "cli/context.hpp"
#include "lapilli/json.hpp"

#include <functional>
#include <mutex>
#include <optional>
#include <set>
#include <string>

struct sqlite3;

namespace revisor::quiz {

using lapilli::Json;

inline constexpr const char* kQuizDbFile = "quizzes.db";

/** resolveQuizDbPath(env): quizzes.db in the directory of the state anchor. */
std::string resolve_quiz_db_path(const cli::Env& env);

struct QuizStoreOptions {
    std::string path;
    /** new Date().toISOString() (the default). */
    std::function<std::string()> now;
    /** randomUUID (the default). */
    std::function<std::string()> create_id;
};

/** The created flag and the record of createIfAbsent. */
struct CreateResult {
    bool created = false;
    Json quiz;
};

/**
 * quizzes.db.
 * Thread-safety: thread-safe. Every call holds one lock, which patch_of may re-enter.
 */
class QuizStore {
public:
    explicit QuizStore(QuizStoreOptions options);
    ~QuizStore();
    QuizStore(const QuizStore&) = delete;
    QuizStore& operator=(const QuizStore&) = delete;

    [[nodiscard]] const std::string& path() const { return options_.path; }
    void close();

    /** The record, or null. */
    Json get(const std::string& id);
    std::set<std::string> list_ids();
    /** list({ kind, limit }): newest first; limit clamped to 1-200, 30 when not an integer. */
    Json list(const std::optional<std::string>& kind, const Json* limit);
    CreateResult create_if_absent(const Json& fields);
    /**
     * update(id, patchOf): `patch_of(current)` inside one write transaction; null leaves the record
     * as it is. Returns the new record, the unchanged one, or null when there is no such quiz.
     */
    Json update(const std::string& id, const std::function<Json(const Json& current)>& patch_of);
    /** addAttempt({ quizId, respondent, answers, score }). */
    Json add_attempt(const std::string& quiz_id, const std::string& respondent, const Json& answers, const Json& score);
    Json list_attempts(const std::string& quiz_id);

private:
    sqlite3* db();
    Json get_locked(const std::string& id);
    template <typename Work>
    auto immediate(Work&& work);

    QuizStoreOptions options_;
    std::recursive_mutex mutex_;
    sqlite3* database_ = nullptr;
};

} // namespace revisor::quiz
