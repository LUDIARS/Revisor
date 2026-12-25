// Domain: review-queue-scheduling
// Waking the short-lived review worker: src/worker-spawn.mjs (ensureReviewWorker),
// src/db-access-boundary.mjs (workerSpawnEnvironment) and src/persistent-queue.mjs.
//
// Node forks `cli.mjs run-worker` detached, sends its output to `<jobs>.worker.log` and waits for
// the child's "ready" IPC message. Lapilli has no IPC channel, so the C++ worker is started as
// `revisor-native run-worker` and names a ready file instead (REVISOR_WORKER_READY_FILE): the
// parent waits until the file appears, the child ends, or the time runs out.
#pragma once

#include "store/job_store.hpp"
#include "worker/local_reporter.hpp"

#include "lapilli/json.hpp"
#include "lapilli/process.hpp"

#include <chrono>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace revisor::worker {

using lapilli::Json;
using EnvList = lapilli::process::EnvList;

/** workerSpawnEnvironment: the DB credentials removed, the worker's own put back, the worker role set. */
EnvList worker_spawn_environment(const EnvList& env);

/** What a detached start needs. */
struct WorkerSpawnRequest {
    std::string executable;
    std::vector<std::string> args;
    std::string cwd;
    EnvList env;
    /** Where stdout and stderr go (appended); empty: nowhere. */
    std::string log_path;
};

/** A started child the parent can watch until it is ready, then let go of. */
struct SpawnedWorker {
    long long pid = 0;
    /** Non-blocking: true once the child has ended, with how it ended in `how` (signal name or exit code). */
    std::function<bool(std::string& how)> exited;
    std::function<void()> kill;
    /** Lets the child run on alone (the parent stops watching; a POSIX child is still reaped). */
    std::function<void()> release;
};

/** Starts `request` in its own session / process group, stdin from the null device. Throws when it cannot start. */
using WorkerSpawner = std::function<SpawnedWorker(const WorkerSpawnRequest& request)>;
SpawnedWorker spawn_detached(const WorkerSpawnRequest& request);

/** Creates `path` when it is missing and, where files have modes, keeps it readable by its owner only. */
bool open_private_log(const std::string& path);

struct EnsureWorkerOptions {
    std::string jobs_path;
    std::string cwd;
    EnvList env;
    /** The revisor-native executable (empty: the running one). */
    std::string executable;
    std::chrono::milliseconds ready_timeout{15'000};
    std::chrono::milliseconds ready_poll{25};
    /** Date.now (the log rotation's clock). */
    std::function<double()> now;
    WorkerSpawner spawn;
    /** Where the ready file is made (empty: the OS temp directory). */
    std::string ready_dir;
};

struct EnsureWorkerResult {
    bool started = false;
    std::string reason;
    long long pid = 0;
    /** workerLogPath(jobsPath), or nullopt when the log could not be opened. */
    std::optional<std::string> log_path;
};

/**
 * ensureReviewWorker: starts a worker unless a live one holds the presence lock. Throws
 * "The review worker did not report readiness in time." or "The review worker exited before
 * starting (how)." as Node's promise rejects.
 */
EnsureWorkerResult ensure_review_worker(const EnsureWorkerOptions& options);

/** Opens (and rotates) `<jobs>.worker.log` the way openWorkerLog does: nullopt when it cannot. */
std::optional<std::string> prepare_worker_log(const std::string& jobs_path, double now_ms);

// ---- src/persistent-queue.mjs ----

struct PersistentQueueOptions {
    store::JobStore* jobs = nullptr;
    LocalPrReporter* reporter = nullptr;
    /** startWorker({ jobsPath }). Empty: no worker is started (ReviewContext passes ensure_review_worker). */
    std::function<void(const std::string& jobs_path)> start_worker;
    /** onWorkerError: a failed wake never fails the submission. */
    std::function<void(const std::exception&)> on_worker_error;
};

/** PersistentPrReviewQueue: records the job, reports it queued and wakes the worker. */
class PersistentReviewQueue {
public:
    explicit PersistentReviewQueue(PersistentQueueOptions options);
    Json submit(const Json& request, bool force = false);
    Json promote(const Json& local_pr_id);
    Json get(const Json& id);
    Json state();

private:
    void wake();
    PersistentQueueOptions options_;
};

// ---- src/repository-access.mjs ----

/** inspectRepositoryAccess: { repository, rootPath, ok, gitDir | reason }. */
using GitCall = std::function<std::string(const std::string& cwd, const std::vector<std::string>& args)>;
Json inspect_repository_access(const Json& repository, const GitCall& run_git);
Json inspect_registered_repositories(const Json& repositories, const GitCall& run_git);
std::vector<Json> unreachable_repositories(const Json& results);
std::string format_repository_access_failure(const Json& result);

} // namespace revisor::worker
