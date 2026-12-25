// Domain: review-queue-scheduling
// The review worker's scheduling: src/queue-read-backoff.mjs, src/review-job-scheduler.mjs,
// src/worker-pool.mjs, src/review-stage-workers.mjs and src/auxiliary-model-selection.mjs.
//
// Node runs one event loop and awaits promises; this port runs each claimed job on its own thread
// and each stage task on its own thread, and the callers block where Node awaits. The queue and the
// stage pools keep Node's order: the same lanes, capacities and priority insertion.
#pragma once

#include "worker/review_flow.hpp"

#include "lapilli/json.hpp"

#include <atomic>
#include <condition_variable>
#include <chrono>
#include <deque>
#include <exception>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace revisor::worker {

using lapilli::Json;

/** A service-log call: (event, detail, level). */
using LogEventCall = std::function<void(const std::string& event, const Json& detail, const std::string& level)>;

// ---- src/queue-read-backoff.mjs ----

struct QueueReadPolicy {
    double initial_delay_ms = 250;
    double max_delay_ms = 30'000;
    double multiplier = 2;
    int max_consecutive_failures = 20;
    double max_failure_duration_ms = 10 * 60'000;
};

/** resolvePolicy: TypeError (js::ThrownError) for a value that is not a positive number. */
void validate_queue_read_policy(const QueueReadPolicy& policy);

struct QueueReadFailureRecord {
    int consecutive_failures = 0;
    long long elapsed_ms = 0;
    long long delay_ms = 0;
    bool exhausted = false;
};

struct QueueReadRecovery {
    int consecutive_failures = 0;
    long long elapsed_ms = 0;
};

class QueueReadBackoff {
public:
    explicit QueueReadBackoff(QueueReadPolicy policy = {});
    [[nodiscard]] int consecutive_failures() const noexcept { return failures_; }
    QueueReadFailureRecord record_failure(long long now_ms);
    std::optional<QueueReadRecovery> record_success(long long now_ms);

private:
    QueueReadPolicy policy_;
    int failures_ = 0;
    std::optional<long long> first_failure_at_;
};

/** QueueReadUnavailableError: the queue reads kept failing; the drain gave up. */
class QueueReadUnavailableError : public std::runtime_error {
public:
    QueueReadUnavailableError(std::string operation, int consecutive_failures, long long elapsed_ms,
                              std::exception_ptr cause);
    std::string operation;
    int consecutive_failures;
    long long elapsed_ms;
    std::exception_ptr cause;
};

/** describeQueueReadError: the error's kind only, never its message. */
Json describe_queue_read_error(const std::exception_ptr& error);

// ---- src/review-job-scheduler.mjs ----

/** The persistent queue as the drain uses it (the caller serializes access to the store). */
struct DrainJobs {
    /** claimNext({ reviewLane }): the claimed job, or null. */
    std::function<Json(const std::string& review_lane)> claim_next;
    /** state(): { queued, running, jobs: [...] }. */
    std::function<Json()> state;
};

struct DrainOptions {
    DrainJobs jobs;
    int concurrency = 1;
    /** settings.fastLaneSlots (null / missing: the default for the concurrency). */
    Json reservation;
    /** run(job). Called on the job's own thread. */
    std::function<void(const Json& job)> run;
    std::chrono::milliseconds queue_check_interval{250};
    QueueReadPolicy queue_read_policy;
    LogEventCall log_event;
    /** Date.now. */
    std::function<long long()> clock;
    /** The pause after a failed queue read (tests replace it). */
    std::function<void(std::chrono::milliseconds)> sleep;
    /** describeQueueReadError (the caller adds what it knows of its store's errors). */
    std::function<Json(const std::exception_ptr&)> describe_error;
};

struct DrainOutcome {
    int ran = 0;
    /** Fast-lane jobs left queued because no fast-lane slot is configured. */
    int held_fast = 0;
};

/** drainReviewJobs: runs queued jobs until the queue is empty and nothing runs. */
DrainOutcome drain_review_jobs(const DrainOptions& options);

// ---- src/auxiliary-model-selection.mjs ----

/** selectAuxiliaryReviewer(activeRequests): the reviewer with the fewest active review calls. */
std::string select_auxiliary_reviewer(const std::vector<Json>& active_requests);

// ---- src/worker-pool.mjs ----

/**
 * Runs one stage request to its end, calling on_progress for each progress record in order.
 * Throws on failure (the message is the task's error). `cancel` turns true when the pool closes.
 * `slot` names the worker the task runs on.
 */
using StageLauncher = std::function<Json(const Json& request, const ProgressCall& on_progress,
                                         const std::atomic<bool>& cancel, const std::string& slot)>;

/** A stage worker that ended without an answer (Node: the forked child exited). */
class StageWorkerExited : public std::runtime_error {
public:
    explicit StageWorkerExited(const std::string& how);
};

struct StagePoolOptions {
    int size = 1;
    Json fast_lane_slots;
    StageLauncher launch;
    std::function<std::string()> create_id;
    std::function<std::string()> now;
    std::function<void(const Json& state)> on_state_change;
    LogEventCall log;
};

struct StageRunOptions {
    int priority = 1;
    std::string review_lane = "standard";
    ProgressCall on_progress;
};

/**
 * PrReviewWorkerPool: `size` workers, a fast-lane reservation, stable priority insertion.
 * Thread-safety: thread-safe. on_progress and on_state_change run on the pool's threads.
 */
class StagePool {
public:
    explicit StagePool(StagePoolOptions options);
    ~StagePool();
    StagePool(const StagePool&) = delete;
    StagePool& operator=(const StagePool&) = delete;

    /** run(request, { priority, reviewLane, onProgress }): blocks until the task settles; throws its error. */
    Json run(const Json& request, const StageRunOptions& options);
    Json state();
    void close();

    [[nodiscard]] int size() const noexcept { return size_; }
    [[nodiscard]] int fast_lane_reservation() const noexcept { return reservation_; }

private:
    struct Task;
    struct Slot {
        std::string id;
    };
    Json state_locked() const;
    Json task_state(const Task& task) const;
    void dispatch_locked();
    void execute(std::shared_ptr<Task> task, std::string slot);
    void notify_state(std::unique_lock<std::mutex>& lock);
    void reap_locked();

    int size_;
    int reservation_;
    StagePoolOptions options_;
    mutable std::mutex mutex_;
    std::deque<std::string> idle_;
    std::vector<std::shared_ptr<Task>> waiting_;
    std::vector<std::shared_ptr<Task>> active_;
    std::vector<std::thread> finished_;
    std::map<std::thread::id, std::thread> threads_;
    std::condition_variable drained_;
    bool closing_ = false;
    int next_worker_id_ = 1;
};

// ---- src/review-stage-workers.mjs ----

struct StageQueueDefinition {
    const char* id;
    const char* label;
    std::vector<std::string> stages;
};
const std::vector<StageQueueDefinition>& stage_queue_definitions();

struct ReviewStageWorkersOptions {
    int size = 1;
    Json fast_lane_slots;
    /** One launcher per pool (the pool id is passed so a test can tell them apart). */
    std::function<StageLauncher(const std::string& queue_id)> launcher_for;
    /** Called with every state change, one call at a time (the pools' threads never overlap in it). */
    std::function<void(const Json& state)> on_state_change;
    std::function<std::string()> create_id;
    std::function<std::string()> now;
    LogEventCall log;
};

/** ReviewStageWorkers: one pool per review concern, each of `size` workers. */
class ReviewStageWorkers {
public:
    explicit ReviewStageWorkers(ReviewStageWorkersOptions options);
    /** run(work, { priority, reviewLane, onProgress }). */
    Json run(const Json& work, const StageRunOptions& options);
    Json state();
    void close();

private:
    void notify_state();
    std::function<void(const Json&)> on_state_change_;
    /** Serializes on_state_change_: each pool calls notify_state from its own worker threads. */
    std::mutex notify_mutex_;
    std::vector<std::pair<std::string, std::unique_ptr<StagePool>>> pools_;
    std::atomic<bool> constructing_{true};
};

} // namespace revisor::worker
