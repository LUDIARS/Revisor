// Domain: pr-notification
// What a review writes back to its local PR: src/local-reporter.mjs (LocalPrReporter and
// pendingReviewProjection). The notices and the decisions around a re-review are in headers of their own,
// which this one includes for its callers.
#pragma once

#include "lapilli/json.hpp"
#include "worker/pr_lifecycle_notice.hpp"
#include "worker/reporter_store.hpp"
#include "worker/retry_review.hpp"
#include "worker/review_flow.hpp"
#include "worker/risk_notice.hpp"
#include "worker/risk_reassessment.hpp"

#include <cstdint>
#include <functional>
#include <optional>
#include <string>

namespace revisor::worker {

using lapilli::Json;

Json pending_review_projection();

struct ReporterOptions {
    std::function<void(const Json& local_pr_id)> after_completed;
    std::function<void(const Json& pull_request)> notify_completion;
    std::function<void(const std::string& event, const Json& pull_request)> notify_review_status;
    Clock now;
    /** Adds a fact to the review's journal (chain/review_journal.hpp). Empty: none is kept. */
    std::function<void(const std::string& job_id, const Json& fact)> journal;
    /** How many jobs of its lane are to run before `job`. */
    std::function<std::int64_t(const Json& job)> jobs_ahead;
    /**
     * Under which rules and tests the review that begins is made (worker/review_basis.hpp); `previous` is the pull
     * request's basis so far. Kept as its `reviewBasis`. Empty: none is kept.
     */
    std::function<Json(const Json& job, const Json* previous)> basis;
};

/** The `data` of a review's chain (spec/interface/local-pr.md, 「応答とエラー」). */
Json review_data(const Json& pull_request);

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
    /**
     * { localPrId, jobId, headSha, type: "begun" | "ended", step, result? }: where the review is, for its unit tree
     * only. The PR's record stays as it is.
     */
    void review_step(const Json& checkpoint);
    /** Another review took the place of `job_id`, or nobody waits for it any more. */
    void superseded(const Json& job_id) const;

private:
    bool is_current(const Json& job) const;
    void announce(const Json& local_pr_id) const;
    void announce_review_status(const std::string& event, const Json& local_pr_id) const;
    void record_ci_progress(const Json& checkpoint, const char* phase);
    std::string now() const;
    /** Never throws: a review does not fail because its journal cannot be written. */
    void tell(const Json* job_id, Json fact, const Json* local_pr_id = nullptr) const;
    void tell_step(const Json& job, const char* type, const char* step, Json result = nullptr) const;
    /** Goes on to the auto-merge (options_.after_completed), as a unit of the review when it passed. */
    void continue_after(const Json& job, const Json& local_pr_id, bool passed) const;

    ReporterStore store_;
    ReporterOptions options_;
};

} // namespace revisor::worker
