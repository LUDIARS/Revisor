// Domain: persistent-review-state
// The review queue: src/job-store.mjs with src/job-columns.mjs, src/job-compaction.mjs,
// src/job-previous-review.mjs and src/job-request-summary.mjs.
#pragma once

#include "cli/context.hpp"
#include "store/revisor_db.hpp"
#include "store/state_store.hpp"

#include "lapilli/json.hpp"

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace revisor::store {

using lapilli::Json;

inline constexpr std::string_view kJobsImportedKey = "jobs_imported";
inline constexpr std::string_view kNextFastLaneKey = "nextFastLaneSequence";
inline constexpr std::string_view kJobsCompactedKey = "jobs_compacted_v1";
inline constexpr int kMaxJobAttempts = 2;

/** normalizeReviewLane: "fast" stays, anything else is "standard". */
std::string normalize_review_lane(const Json* value);

// --- job-columns.mjs -----------------------------------------------------------------------------
void ensure_job_columns(Db& db);
/** jobColumnValues as bound values in column order. */
Params job_column_values(const Json& job);
void save_job_row(Executor& tx, const Json& job, const Json& record);
inline void save_job_row(Executor& tx, const Json& job) { save_job_row(tx, job, job); }
Json job_summary_from_row(const Row& row);
bool has_unindexed_jobs(Executor& db);
std::int64_t backfill_job_columns(Executor& tx);
/** "id, status, review_lane, …". */
const std::string& job_summary_columns();

// --- job-previous-review.mjs ---------------------------------------------------------------------
void ensure_previous_review_table(Executor& db);
struct DetachedRequest {
    Json request;
    Json previous_review; // null when there was none
};
DetachedRequest detach_previous_review(const Json* request);
void store_previous_review(Executor& tx, const Json& job_id, const Json& request, const Json& previous_review,
                           const Json& created_at);
Json attach_previous_review(Executor& db, const Json& job);
void drop_previous_review(Executor& tx, const Json& job_id);
std::int64_t drop_orphan_previous_reviews(Executor& tx);

// --- job-request-summary.mjs ---------------------------------------------------------------------
bool is_summarized_request(const Json* request);
Json summarize_settled_request(const Json& request);

// --- job-compaction.mjs --------------------------------------------------------------------------
bool needs_job_compaction(Executor& db);
std::int64_t compact_jobs(Db& db);

// --- job-store.mjs -------------------------------------------------------------------------------

/** resolveJobsPath (the state DB). */
std::string resolve_jobs_path(const cli::Env& env);

struct JobStoreOptions {
    std::optional<std::string> path;
    std::optional<DbTarget> database;
    std::optional<std::string> legacy_path; // default: revisor.jobs.json beside resolve_state_path(env)
    NowFn now;
    IdFn create_id;
    /** The pid written into a claimed job (process.pid). */
    std::function<long long()> pid;
    /** processIsGone (tests replace it). */
    std::function<bool(const Json*)> process_is_gone;
};

struct EnqueueOutcome {
    Json job;
    bool created = false;
};

struct ReclaimOutcome {
    Json requeued = Json::array();
    Json exhausted = Json::array();
};

class JobStore {
public:
    explicit JobStore(const cli::Env& env, JobStoreOptions options = {});
    ~JobStore();
    JobStore(const JobStore&) = delete;
    JobStore& operator=(const JobStore&) = delete;

    [[nodiscard]] const std::string& path() const noexcept { return path_; }

    void ready();
    void close();
    Db& database();

    EnqueueOutcome enqueue(const Json& request, bool force = false);
    /** null when nothing is queued. `review_lane` nullptr: any lane. */
    Json claim_next(const Json* review_lane = nullptr);
    Json promote(const Json& local_pr_id);
    Json settle(const Json& id, const Json& status, const Json& error);
    ReclaimOutcome reclaim_abandoned();
    Json abandon_for_local_pr(const Json* local_pr_id, const Json* reason);
    Json get(const Json& id);
    Json list();
    Json state();

private:
    std::unique_ptr<Db> open();
    void import_legacy(Db& db, std::optional<Json> displaced);
    void repair_unindexed(Db& db);
    template <typename Run>
    auto mutate(Run&& run) {
        return database().transaction([&](Tx& tx) { return run(tx); }, TransactionMode::rows);
    }
    std::vector<Json> jobs_where(Executor& db, const std::string& condition, const Params& params = {});
    std::optional<Json> load_job(Executor& db, const Json& id);
    void save_settled(Executor& tx, Json& job);

    std::string path_;
    DbTarget target_;
    std::string legacy_path_;
    NowFn now_;
    IdFn create_id_;
    std::function<long long()> pid_;
    std::function<bool(const Json*)> process_is_gone_;
    std::unique_ptr<Db> db_;
};

} // namespace revisor::store
