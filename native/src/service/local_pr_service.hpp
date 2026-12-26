// Domain: local-pr-lifecycle
// The write paths of LocalPrService (src/local-pr-service.mjs): registering a repository, submitting,
// re-reviewing, promoting, closing and recovering local PRs, the squash merge with its board
// projection, and the auto-merge sweep. The read paths stay in server::StoreServices.
//
// Every collaborator the Node constructor takes with a default is a function here, so the parity
// protocol can give both sides the same fakes; default_local_pr_service_options wires the real ones.
#pragma once

#include "cli/context.hpp"
#include "merge/merge_progress.hpp"
#include "merge/publication_records.hpp"
#include "store/job_store.hpp"
#include "store/state_store.hpp"
#include "worker/local_reporter.hpp"

#include "lapilli/json.hpp"

#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>

namespace revisor::service {

using lapilli::Json;

/** appendSourceLinks(body, sourceLinks) of src/source-links.mjs. */
Json append_source_links(const Json& body, const Json* source_links);

/** REVIEW_RESTART_REASONS. */
namespace restart_reason {
inline constexpr const char* manual = "manual";
inline constexpr const char* interrupted = "interrupted";
inline constexpr const char* stale_content = "stale_content";
inline constexpr const char* risk_reassessment = "risk_reassessment";
} // namespace restart_reason

struct GuardOptions {
    std::string repo_path;
    std::string cli_path;
    std::string state_path;
};

/** The review queue's admission side (PersistentPrReviewQueue). */
struct ReviewQueuePort {
    std::function<Json(const Json& request, bool force)> submit;
    std::function<Json(const Json& local_pr_id)> promote;
};

/** The arguments of `merge({ repository, pullRequest, env, ... })`. */
struct MergeCall {
    Json repository;
    Json pull_request;
    bool allow_system_failure_override = false;
    bool auto_merge = false;
    bool defer_push = false;
    /** { reason, actor? }, or discarded when the merge is not a bypass. */
    Json bypass;
    merge::MergeProgress* progress = nullptr;
};

/** What is running right now, shared by the services of one process (each works on its own connections). */
struct MergeActivity {
    std::mutex mutex;
    std::set<std::string> merging;
    bool sweeping = false;
};

/** What prepare_queued_review found. */
struct QueuedReviewPreparation {
    /** Set when the head conflicts with the base: the review is not run. */
    std::optional<std::string> conflict;
};

struct LocalPrServiceOptions {
    store::LocalPrStore* store = nullptr;
    ReviewQueuePort queue;
    /** The durable jobs (abandonForLocalPr, list); null: the legacy queue without them. */
    store::JobStore* jobs = nullptr;
    std::function<bool(const GuardOptions&)> guard_needs_install;
    std::function<std::string(const GuardOptions&)> install_guard;
    /** Answers the publication: a merge commit SHA (string) or { mergeCommitSha, releaseTag?, ... }. */
    std::function<Json(const MergeCall&)> merge;
    /** prepareMerge({ repository, pullRequest, statePath }): the merge repository ({ rootPath, ... }). */
    std::function<Json(const Json& repository, const Json& pull_request, const std::string& state_path)> prepare_merge;
    std::function<void(const Json& merge_repository, const Json& base_ref)> refresh_review_base;
    /** Empty: no early probe. Answers null or { status, reason }. */
    std::function<Json(const Json& merge_repository, const Json& base_ref, const Json& head_sha)> probe_mergeability;
    std::function<void(const merge::FailureText& error, const Json& repository, const Json& pull_request,
                       const Json& merge_root_path)>
        log_merge_failure;
    /** syncCheckout({ sourceRootPath, mergeRootPath, baseRef }): { synced, reason? }. */
    std::function<Json(const Json& source_root, const Json& merge_root, const Json& base_ref)> sync_checkout;
    /** inspectCheckout({ repoPath, baseRef, mergeCommitSha }): { state, detail, baseSha }. */
    std::function<Json(const Json& repo_path, const Json& base_ref, const Json& merge_commit_sha)> inspect_checkout;
    std::function<void(const std::string& root_path)> prepare_version_file;
    std::string cli_path;
    cli::Env env;
    std::function<Json()> load_settings;
    /** serviceLog(event, detail, { level }); level "info" when the Node call gives none. */
    std::function<void(const std::string& event, const Json& detail, const std::string& level)> log;
    /** Empty: no lifecycle notifier. */
    std::function<void(const std::string& event, const Json& pull_request)> notify_lifecycle;
    /** A merge gave the PR back (conflict) without a lifecycle event. Empty: nobody is told. */
    std::function<void(const Json& pull_request)> notify_returned;
    /** Empty: no risk notifier. */
    worker::RiskNotify notify_risk;
    /** The review jobs that were settled without a review. Empty: nobody is told. */
    std::function<void(const Json& jobs)> notify_abandoned;
    /** Empty: no restart notifier. */
    std::function<void(const Json& pull_request, const std::string& reason)> notify_review_restart;
    merge::PublicationCoordinator* publication_coordinator = nullptr;
    /** Empty: this service's own. */
    std::shared_ptr<MergeActivity> activity;
    /**
     * true: a submission only records the PR and the job; the review worker prepares the merge
     * repository and probes the base (prepare_queued_review) before it runs the review. false: both
     * happen before the submission answers, as in src/local-pr-service.mjs.
     */
    bool defer_preparation = false;
    /** new Date().toISOString(). */
    std::function<std::string()> now;
    /** process.stderr.write. */
    std::function<void(const std::string& text)> write_stderr;
};

/**
 * The write paths of a local PR: submit, re-review, close, merge, auto-merge.
 * Thread-safety: thread-compatible (ReviewContext runs the calls one at a time), except
 * prepare_queued_review. Services that share a MergeActivity see each other's running merges and sweep.
 */
class LocalPrService {
public:
    explicit LocalPrService(LocalPrServiceOptions options);

    Json register_repository(const Json& registration);
    Json update_repository_notify(const Json& repository, const Json& notify);
    Json submit_pull_request(const Json& submission);
    /** options: { fastLane?, force?, noticeSessionId? }. */
    Json retry_pull_request(const Json& id, const Json& options);
    /** options: { sessionId? }. */
    Json promote_pull_request(const Json& id, const Json& options);
    /** options: { reason }. */
    Json close_pull_request(const Json& id, const Json& options);
    Json recover_interrupted_reviews();
    /** options: { humanApproved = true, bypass = null, deferPush = false }. */
    /** `progress` follows it, unless null. With it, options.headSha has to be the head the merge finds. */
    Json merge_pull_request(const Json& id, const Json& options, merge::MergeProgress* progress = nullptr);
    Json sweep_auto_merge();
    Json auto_merge_if_eligible(const Json& id);
    /** The records prepare_queued_review needs ({ repository, pullRequest }), or null when the request asks for none. */
    Json queued_review_source(const Json& request);
    /**
     * The preparation a deferred submission left to the worker: the merge repository, the review base
     * and, for a new submission, the early conflict probe. Only git and the disk, no store access, so it
     * may run beside other calls. Throws when the repository cannot be prepared.
     */
    [[nodiscard]] QueuedReviewPreparation prepare_queued_review(const Json& request, const Json& source) const;

    [[nodiscard]] const std::optional<std::string>& lifecycle_lock_path() const noexcept { return lifecycle_lock_path_; }

private:
    struct RequeueOptions {
        bool announce_failure = true;
        bool force_full_review = false;
        Json notice_session_id;
        bool allow_active_same_head = false;
        std::optional<std::string> review_lane;
        std::optional<std::string> reason;
    };

    Json reuse_submitted_pull_request(const Json& existing, const Json& submission, const Json& repository);
    Json probe_base_mergeability(const Json& repository, const Json& pull_request) const;
    bool reviewed_content_unchanged(const Json& repository, const Json& pull_request, const Json& refs);
    bool admit_stale_requeue(const Json& id, const Json& head_sha);
    Json requeue(const Json& pull_request, RequeueOptions options);
    void announce_review_restart(const Json& pull_request, const std::string& reason);
    void announce_stage_reuse(const Json& pull_request, const Json& reused_stages, const Json& scope);
    Json abandon_stalled_review(const Json& pull_request);
    Json settle_obsolete_review_jobs(const Json& pull_request, const std::string& reason);
    Json abandon_jobs(const Json& pull_request, const std::string& reason);
    bool has_active_review_job(const Json& pull_request_id, bool unknown_is_active = true);
    Json enqueue(const Json& repository, const Json& pull_request, bool force, bool announce_failure,
                 const Json& request_options);
    Json record_checkout_sync(const Json& pull_request, const Json& repository, const Json& merge_commit_sha,
                              const Json& sync_reason);
    /** False when a notice could not be sent. */
    bool announce_lifecycle(const std::string& event, const Json& pull_request);
    Json merge_once(const Json& id, bool human_approved, const Json& bypass, const Json& options, merge::MergeProgress* progress);
    void assert_fast_lane_available();
    worker::ReporterStore reporter_store();
    std::string now();
    void log(const std::string& event, const Json& detail, const std::string& level = "info");

    LocalPrServiceOptions options_;
    std::optional<std::string> lifecycle_lock_path_;
};

} // namespace revisor::service
