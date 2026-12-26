// Domain: persistent-review-state
// The state retention sweep: src/retention/retention-policy.mjs, pull-request-retention.mjs,
// queue-retention.mjs, retention-sweep.mjs and worker-log-retention.mjs.
#pragma once

#include "cli/context.hpp"
#include "store/blobs.hpp"
#include "store/revisor_db.hpp"
#include "store/state_store.hpp"

#include "lapilli/json.hpp"

#include <optional>
#include <string>

namespace revisor::store {

using lapilli::Json;

inline constexpr std::string_view kRetentionLastSuccessKey = "retention.last_success_at";

struct RetentionDays {
    double pull_request_blobs = 90;
    double pull_request_identifiers = 180;
    double pull_request_records = 365;
    double settled_jobs = 30;
    double push_handoffs = 30;
    double push_handoff_markers = 365;
    double worker_log = 14;
};

/** cutoffIso. */
std::string cutoff_iso(double now_ms, double days);
/** retentionCutoffs: { pullRequestBlobs, pullRequestIdentifiers, … } as ISO strings. */
Json retention_cutoffs(double now_ms, const RetentionDays& days = {});
/** pullRequestOrigin: a string, or nullptr (null). */
std::optional<std::string> pull_request_origin(const Json& record);
bool is_past(const std::optional<std::string>& origin, const Json& cutoff);

Json scrub_identifiers(const Json& record, const std::string& at);
bool identifiers_removed(const Json& record);
Json without_blobs(const Json& record, const std::string& at);
/** planPullRequest: "delete", "scrub_and_drop_blobs", "scrub", "drop_blobs" or "" (null). */
std::string plan_pull_request(const Json& record, const Json& cutoffs, bool has_blobs);

Json plan_pull_request_retention(Executor& db, const Json& cutoffs);
Json apply_pull_request_retention(Db& db, const Json& cutoffs, const NowFn& now);
Json plan_queue_retention(Executor& db, const Json& cutoffs);
Json apply_queue_retention(Db& db, const Json& cutoffs);

/** prepareStateForRetention: opens (and so migrates) the PR store, the job store and the ledger. */
void prepare_state_for_retention(const cli::Env& env, const std::string& path, const DbTarget& target = {});
Json plan_retention(Db& db, double now_ms);
/** applyRetention. `max_convert_batches` -1: all. */
Json apply_retention(Db& db, double now_ms, const NowFn& now, long long max_convert_batches = -1);
std::string describe_retention_result(const Json& result);

struct WorkerLogRotation {
    bool rotated = false;
    std::string reason; // "age", "size" or "" (null)
};
/** workerLogSegmentStart (ms), nullopt when there is no file. */
std::optional<double> worker_log_segment_start(const std::string& path);
/** rotateWorkerLog. `max_bytes` < 0: no size limit. */
WorkerLogRotation rotate_worker_log(const std::string& path, double now_ms, double max_age_days = 14,
                                    double max_bytes = -1);

} // namespace revisor::store
