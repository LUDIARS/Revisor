// createReviewContext (src/review-context.mjs): the state store, the job store, the reporter, the
// persistent queue and LocalPrService wired with the real collaborators, as the server, the worker
// and a one-shot CLI each need them.
//
// The lifecycle, review-restart and completion notifications (Discord, Concordia chat, repository
// notifications) come with the notification step of stage 5e; until then those notifiers are left
// out, which LocalPrService and the reporter read as "no notifier". The risk notice is wired.
#pragma once

#include "cli/context.hpp"
#include "merge/publication_records.hpp"
#include "service/local_pr_service.hpp"
#include "store/job_store.hpp"
#include "store/state_store.hpp"
#include "worker/local_reporter.hpp"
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

struct ReviewContextOptions {
    cli::Env env = cli::Env::current();
    std::string cwd;
    /** Empty: ensure_review_worker (the persistent queue's default). */
    std::function<void(const std::string& jobs_path)> start_worker;
    /** onWorkerError: a failed wake never fails the submission (the server writes it to stderr). */
    std::function<void(const std::exception&)> on_worker_error;
    /** The state store's onEvent (the server's UI event stream). */
    store::EventFn on_event;
};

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
    std::mutex calls_;
    bool closed_ = false;
};

} // namespace revisor::service
