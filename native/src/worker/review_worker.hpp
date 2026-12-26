// Domain: review-queue-scheduling
// The short-lived review worker: src/worker-command.mjs (runReviewWorker, runOne) and
// src/worker-state.mjs. It drains the persistent queue and ends; while it runs it holds the presence
// lock `<jobs>.worker`, and it publishes its stage pools in `<jobs>.workers.json`.
//
// The stores are reached through the functions below, so the drain can be driven by fakes. Every
// call into the queue and the reporter is made under one lock: the jobs run on their own threads,
// and the SQLite connections are not shared between threads at the same time.
#pragma once

#include "worker/local_reporter.hpp"
#include "worker/review_runner.hpp"
#include "worker/review_scheduler.hpp"

#include <functional>
#include <mutex>
#include <optional>
#include <string>

namespace revisor::worker {

struct ReviewWorkerJobs {
    std::function<Json(const std::string& review_lane)> claim_next;
    std::function<Json()> state;
    /** settle(id, { status, error }). `error` is null for a completed job. */
    std::function<void(const Json& id, const std::string& status, const Json& error)> settle;
    /** reclaimAbandoned(): { requeued: [...], exhausted: [...] }. */
    std::function<Json()> reclaim_abandoned;
};

/**
 * The preparation a submission left to the worker (LocalPrService::prepare_queued_review). `load` reads the
 * stores and runs under the worker's store lock; `prepare` runs git outside it.
 */
struct ReviewPreparer {
    std::function<Json(const Json& request)> load;
    /** The conflict's reason when the head cannot be merged into its base; the review is not run then. */
    std::function<std::optional<std::string>(const Json& request, const Json& source)> prepare;
};

struct ReviewWorkerDeps {
    ReviewWorkerJobs jobs;
    LocalPrReporter* reporter = nullptr;
    /** The runner's settings; the worker adds schedule_work and the stage callbacks. */
    RunnerDeps runner;
    /** createPrReviewRunner(deps)(request) (tests replace it). */
    std::function<Json(const RunnerDeps& deps, const Json& request)> run_pr = run_pr_review;
    /** Empty members: the requests come prepared. */
    ReviewPreparer preparer;
    int worker_count = 1;
    Json fast_lane_slots;
    /** The stage launcher of each pool (the child process by default). */
    std::function<StageLauncher(const std::string& queue_id)> launcher_for;
    /** tryAcquireLock(<jobs>.worker): the release function, or an empty one when another worker holds it. */
    std::function<std::function<void()>()> acquire_presence;
    std::function<void(const Json& state)> write_state;
    std::function<void()> clear_state;
    /** Tells the process that started this worker that it is up. */
    std::function<void()> signal_ready;
    std::function<void(const std::string& line)> log;
    LogEventCall log_event;
    /** localPrService.recoverInterruptedReviews(): { recovered: [...], failed: [...] }. */
    std::function<Json()> recover_interrupted_reviews;
    /** localPrService.sweepAutoMerge(): { merged, failed }. */
    std::function<Json()> sweep_auto_merge;
    QueueReadPolicy queue_read_policy;
    std::chrono::milliseconds queue_check_interval{250};
    std::function<Json(const std::exception_ptr&)> describe_error;
};

struct ReviewWorkerOutcome {
    int ran = 0;
    bool skipped = false;
    int held_fast = 0;
};

/** runReviewWorker: drains the queue and returns once it is empty (or another worker holds it). */
ReviewWorkerOutcome run_review_worker(ReviewWorkerDeps deps);

// ---- src/worker-state.mjs ----

/** workerStatePath(jobsPath). */
std::string worker_state_path(const std::string& jobs_path);
/** workerPresencePath(jobsPath). */
std::string worker_presence_path(const std::string& jobs_path);
/** workerLogPath(jobsPath). */
std::string worker_log_path(const std::string& jobs_path);
/** writeWorkerState: { ...state, pid }, written atomically; a failure is ignored. */
void write_worker_state(const std::string& jobs_path, const Json& state);
/** clearWorkerState: removes the file only when this process wrote it. */
void clear_worker_state(const std::string& jobs_path);
/** readWorkerState: { queues } while a live worker holds the presence lock, else { queues: [] }. */
Json read_worker_state(const std::string& jobs_path);

} // namespace revisor::worker
