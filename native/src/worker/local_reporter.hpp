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
