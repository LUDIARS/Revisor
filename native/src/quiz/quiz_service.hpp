// Domain: service-quiz
// The use cases of the service-quiz domain (src/quiz-service.mjs): start generation for the day or
// for a high-risk merge, recover interrupted generation, and score attempts. Generation runs on a
// thread of its own inside the server process, as Node runs it asynchronously in startRevisor.
#pragma once

#include "quiz/quiz.hpp"
#include "quiz/quiz_store.hpp"

#include <condition_variable>
#include <cstddef>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>

namespace revisor::quiz {

inline constexpr long long kQuizTimeoutMs = 6LL * 60 * 1000;
inline constexpr double kStaleGenerationMs = 15.0 * 60 * 1000;
inline constexpr int kMaxGenerationAttempts = 3;

/** QuizRequestError: a request the service refuses, with the HTTP status to answer. */
class QuizRequestError : public std::runtime_error {
public:
    QuizRequestError(int status, const std::string& message) : std::runtime_error(message), status_(status) {}
    [[nodiscard]] int status() const noexcept { return status_; }

private:
    int status_;
};

/** What the service asks of the auxiliary model (runReviewer's options). */
struct QuizReviewRequest {
    std::string cwd;
    std::string prompt;
    bool read_only = true;
    std::string purpose = "auxiliary";
    std::string effort = "medium";
    long long timeout_ms = kQuizTimeoutMs;
};

struct QuizServiceOptions {
    QuizStore* store = nullptr;
    std::function<Json()> list_repositories;
    /** The registered repository, or null. */
    std::function<Json(const std::string& repository)> get_repository;
    std::function<Json()> list_pull_requests;
    /** runReviewer (the default): the process result, { ok, exitCode, stdout, … }. */
    std::function<Json(const QuizReviewRequest&)> review;
    /** collectDailyMaterial (the default, through git). */
    std::function<Json(const Json& repository, const std::string& date)> collect_daily;
    /** collectMergeMaterial (the default, through git). */
    std::function<Json(const Json& repository, const Json& pull_request)> collect_merge;
    /** Date.now() (the default). */
    std::function<double()> now_ms;
    std::string since = kDefaultQuizSince;
    /** Generations at the same time; the others wait their turn in the order they were started. */
    std::size_t max_generations = 2;
    std::function<void(const std::string& event, const Json& fields)> log;
};

/**
 * The quizzes: starts generations on threads of its own and grades the answers.
 * Thread-safety: thread-safe. The callbacks in the options run on the caller's thread and on generation threads.
 */
class QuizService {
public:
    explicit QuizService(QuizServiceOptions options);
    /** Waits for every generation this object started. */
    ~QuizService();
    QuizService(const QuizService&) = delete;
    QuizService& operator=(const QuizService&) = delete;

    /** Returns when every generation started so far has settled (tests, shutdown). */
    void settled();
    /** True while a generation is running. */
    bool running();

    /** list({ kind, limit }). Throws QuizRequestError. */
    Json list(const Json* kind, const Json* limit);
    Json get(const std::string& id);
    /** requestDaily({ date, repository }): { created, quiz }. */
    Json request_daily(const Json* date, const Json* repository);
    /** sweepMerged(): { started }. */
    Json sweep_merged();
    Json retry(const std::string& id);
    void recover_interrupted();
    Json submit_attempt(const std::string& id, const Json* body);

    /** The quizService.<name> calls of the request handler, or nullopt for another name. */
    std::optional<Json> call(std::string_view name, const Json& args);

private:
    using Loader = std::function<Json()>;
    /**
     * #start: marks the quiz generating and starts its generation, which waits until the returned
     * handle is released, so a response read right after #start shows "generating" as Node's does.
     */
    std::shared_ptr<void> start(const std::string& id, Loader load_material);
    void take_turn(const std::string& id);
    void generate(const std::string& id, const Loader& load_material);
    Json daily_material(const std::string& date, const Json& requested);
    Json merge_material(const Json& pull_request);
    Json summary(const std::string& quiz_id);
    Json fail(const std::string& id, const std::string& code, const std::optional<std::string>& detail);
    std::string now_iso() const;

    QuizServiceOptions options_;
    std::mutex mutex_;
    std::condition_variable settled_;
    std::map<std::string, std::thread> in_flight_;
    std::vector<std::thread> finished_;
    /** The started quizzes that have not taken a turn yet, oldest first. */
    std::deque<std::string> waiting_;
    std::size_t generating_ = 0;
    std::condition_variable turn_;
};

} // namespace revisor::quiz
