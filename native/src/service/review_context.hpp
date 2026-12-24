// Domain: review-plan
// createReviewContext (src/review-context.mjs): the state store, the job store, the reporter, the
// persistent queue and LocalPrService wired with the real collaborators, as the server, the worker
// and a one-shot CLI each need them.
//
// The notifiers are the Node ones: the lifecycle notice (repository targets on a merge, then
// Revisor's Discord webhook or the submitting session's Concordia chat), the risk notice, the
// review restart and the completion notice (Concordia session inject, recorded on the PR).
#pragma once

#include "cli/context.hpp"
#include "merge/publication_records.hpp"
#include "service/local_pr_service.hpp"
#include "store/job_store.hpp"
#include "store/state_store.hpp"
#include "worker/local_reporter.hpp"
#include "worker/notices.hpp"
#include "worker/worker_spawn.hpp"

#include "lapilli/json.hpp"

#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>

namespace revisor::service {

/**
 * The real collaborators of LocalPrService for `env` and `cwd`: the squash merge, the merge
 * repository, the base refresh and probe, the checkout sync and inspection, the failure log, the
 * push guard (the native `revisor` CLI next to this executable runs guard-push) and the risk notice.
 */
LocalPrServiceOptions default_local_pr_service_options(const cli::Env& env, const std::string& cwd);

/**
 * announceLifecycle(event, pullRequest) of createReviewContext: on merged / bypass_merged the
 * repository's "merged" targets first, then Revisor's Discord webhook when one is configured, else
 * the submitting session's 報告 channel through Concordia.
 */
void announce_lifecycle(const std::string& event, const Json& pull_request, store::LocalPrStore& store,
                        const cli::Env& env, const std::string& cwd, const worker::NoticePost& post);

struct ReviewContextOptions {
    cli::Env env = cli::Env::current();
    std::string cwd;
    /** Empty: ensure_review_worker (the persistent queue's default). */
    std::function<void(const std::string& jobs_path)> start_worker;
    /** onWorkerError: a failed wake never fails the submission (the server writes it to stderr). */
    std::function<void(const std::exception&)> on_worker_error;
    /** The state store's onEvent (the server's UI event stream). */
    store::EventFn on_event;
    /**
     * The shadow run (stage 5f): no notice leaves (lifecycle, completion, review restart, risk), the
     * review base is not refreshed from the hosting service and a passed review does not go on to the
     * auto-merge.
     */
    bool quiet = false;
};

/**
 * LocalPrService with the stores, the queue and the reporter it works on.
 * Thread-safety: call() is thread-safe and runs one call at a time; the accessors are for the thread that
 * owns the context.
 */
class ReviewContext {
public:
    explicit ReviewContext(ReviewContextOptions options);
    ~ReviewContext();
    ReviewContext(const ReviewContext&) = delete;
    ReviewContext& operator=(const ReviewContext&) = delete;

    store::LocalPrStore& store() { return store_; }
    store::JobStore& jobs() { return jobs_; }
    worker::LocalPrReporter& reporter() { return *reporter_; }
    worker::ReporterStore reporter_store() const { return reporter_store_; }
    LocalPrService& service() { return *service_; }

    /**
     * The server's write calls ("localPrService.submitPullRequest", ...), one at a time on this
     * context's own store connections. nullopt when `name` is not one of them. Errors come out as
     * js::ThrownError with the Node error name (RevisorError, MergeConflictError, ...).
     */
    std::optional<Json> call(std::string_view name, const Json& args);

    void close();

private:
    ReviewContextOptions options_;
    store::LocalPrStore store_;
    store::JobStore jobs_;
    worker::ReporterStore reporter_store_;
    std::unique_ptr<worker::LocalPrReporter> reporter_;
    std::unique_ptr<worker::PersistentReviewQueue> queue_;
    merge::PublicationCoordinator coordinator_;
    std::unique_ptr<LocalPrService> service_;
    worker::NoticePost post_;
    std::mutex calls_;
    bool closed_ = false;
};

} // namespace revisor::service
