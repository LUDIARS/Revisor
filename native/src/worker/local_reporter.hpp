// Domain: pr-notification
// Stage 5d: what a review writes back to its local PR, and the decisions around a re-review.
//
//   src/local-reporter.mjs      LocalPrReporter and pendingReviewProjection
//   src/pr-lifecycle-notice.mjs the lifecycle message (Discord / the PR's event log)
//   src/retry-review.mjs        which stages a re-review runs again
//   src/risk-notice.mjs         the risk notice text and the Cc system-channel post
//   src/risk-reassessment.mjs   notifyRiskOnce and the risk reassessment cycle
//
// The store is reached through ReporterStore, so the reporter runs over the C++ state store in
// the worker and over a scripted store in the parity harness. A missing record is a null Json.
#pragma once

#include "lapilli/json.hpp"
#include "worker/review_flow.hpp"

#include <functional>
#include <optional>
#include <string>

namespace revisor::worker {

using lapilli::Json;

// ---- src/pr-lifecycle-notice.mjs ----

/** pullRequestLifecycleMessage(event, pullRequest). Throws TypeError on an unknown event. */
std::string pull_request_lifecycle_message(const Json* event, const Json* pull_request);
/** pullRequestLifecycleTone(event). */
std::string pull_request_lifecycle_tone(const Json* event);

// ---- src/retry-review.mjs ----

Json failed_verification_targets(const Json* pull_request);
/** retryReviewScope(pullRequest, currentHeadSha, { reviewedContentUnchanged }). */
Json retry_review_scope(const Json* pull_request, const Json* current_head_sha, const Json* options);
bool conflict_resolution_after_review(const Json* pull_request);

// ---- src/risk-notice.mjs ----

std::string risk_notice_text(const Json* event, const Json* pull_request);

/** POST url with a JSON body; nullopt when the request failed (time-out, refused). */
using RiskTransport = std::function<std::optional<HttpAnswer>(const std::string& url, const std::string& body)>;
/** notifyRiskSystem({ baseUrl, event, pullRequest, transport }). */
std::string notify_risk_system(const Json* base_url, const Json* event, const Json* pull_request,
                               const RiskTransport& transport);

// ---- the store ----

struct ReporterStore {
    std::function<Json(const Json& id)> get_pull_request;
    std::function<void(const Json& id, const Json& patch)> update_pull_request;
    /** create_patch gets the current record and returns the patch; the answer is the updated record. */
    std::function<Json(const Json& id, const std::function<Json(const Json& current)>& create_patch)>
        update_pull_request_with;
    /** Empty when the store has no event log. */
    std::function<void(const Json& id, const Json& event)> append_pull_request_event;
    /** The store's file path, empty for an in-memory store (the risk cycle locks on it). */
    std::string path;
};

using Clock = std::function<std::string()>;

// ---- src/risk-reassessment.mjs ----

/** notify(event, reserved record) → the status string; throwing reads as "unknown". */
using RiskNotify = std::function<std::string(const std::string& event, const Json& pull_request)>;
void notify_risk_once(const ReporterStore& store, const Json& id, const std::string& event, const RiskNotify& notify,
                      const Clock& now);
/** handleRiskReassessment({ store, id, enabled, requeue, notify, now }). */
bool handle_risk_reassessment(const ReporterStore& store, const Json& id, const Json* enabled,
                              const std::function<void(const Json& reserved)>& requeue, const RiskNotify& notify,
                              const Clock& now);

// ---- src/local-reporter.mjs ----

Json pending_review_projection();

struct ReporterOptions {
    std::function<void(const Json& local_pr_id)> after_completed;
    std::function<void(const Json& pull_request)> notify_completion;
    std::function<void(const std::string& event, const Json& pull_request)> notify_review_status;
    Clock now;
};

class LocalPrReporter {
public:
    /** Throws TypeError when the store cannot read and write pull requests. */
    LocalPrReporter(ReporterStore store, ReporterOptions options);

    void queued(const Json& job);
    void running(const Json& job);
    /** { localPrId, jobId, stage, headSha, at }. */
    void review_stage_started(const Json& checkpoint);
    void review_ci_started(const Json& checkpoint);
    void review_ci_result(const Json& checkpoint);
    /** { localPrId, jobId, stage, headSha, ...payload }. */
    void review_stage_completed(const Json& checkpoint);
    void narrative_reconciled(const Json& local_pr_id, const Json& narrative);
    void completed(const Json& job);
    void failed(const Json& job);
    /** The head conflicts with its base: the PR goes back to its submitter without a review. */
    void conflicted(const Json& job, const std::string& reason);

private:
    bool is_current(const Json& job) const;
    void announce(const Json& local_pr_id) const;
    void announce_review_status(const std::string& event, const Json& local_pr_id) const;
    void record_ci_progress(const Json& checkpoint, const char* phase);
    std::string now() const;

    ReporterStore store_;
    ReporterOptions options_;
};

} // namespace revisor::worker
