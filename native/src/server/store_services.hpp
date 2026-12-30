// Domain: local-pr-lifecycle
// The services the native server answers from the state DB (stage 4d): the read and record parts
// of LocalPrService (src/local-pr-service.mjs), the job queue's state, the review-work view's
// worker state file (src/review-work-state.mjs without KVS), the push handoff ledger, and the
// repositories' refactoring proposals (src/refactoring-proposal*.mjs).
//
// The write calls (register, submit, retry, promote, close, merge, sweep) go to the review context
// through StoreServicesOptions::write_calls (stage 5e). Releases, diffs, changes, service versions,
// publish-pending and quizzes come through write_calls too; until then those calls fail with "<name> is not
// available in the native server yet."
#pragma once

#include "cli/context.hpp"
#include "server/request_handler.hpp"
#include "store/handoff_store.hpp"
#include "store/job_store.hpp"
#include "store/state_store.hpp"

#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace revisor::server {

/** refactoringProposal(pullRequest); `pull_request` may be null (no measured review). */
Json refactoring_proposal(const Json* pull_request);

/**
 * projectRefactoringProposals(repositories, pullRequests, { proposalOf }): each repository with the
 * proposal of its newest completed, measured review.
 */
Json project_refactoring_proposals(const Json& repositories, const Json& pull_requests,
                                   const std::function<Json(const Json&)>& proposal_of);

/** decisionSettingsKey(settings). */
std::string decision_settings_key(const Json& settings);

struct StoreServicesOptions {
    cli::Env env;
    /** readSettings(env), read on every decision (the default). */
    std::function<Json()> load_settings;
    /** new Date().toISOString() (the default). */
    std::function<std::string()> now;
    /**
     * The write calls (submit, merge, retry, close, promote, register, sweep) of the review context,
     * or nullopt for a name it does not take. Called outside this object's lock, so a merge does not
     * hold up the board's reads; the review context serializes its own calls.
     */
    std::function<std::optional<Json>(std::string_view name, const Json& args)> write_calls;
    /** Further members `has` reports, served by write_calls ("quizService", "pullRequestDiffs"). */
    std::vector<std::string> extra_members;
};

/**
 * The request handler's services on the real stores.
 * Thread-safety: thread-safe. Reads run one at a time; the write calls run outside the lock.
 */
class StoreServices final : public Services {
public:
    StoreServices(store::LocalPrStore& store, store::JobStore& jobs, StoreServicesOptions options);
    ~StoreServices() override;

    [[nodiscard]] bool has(std::string_view name) override;
    Json call(std::string_view name, const Json& args, std::string* identity = nullptr) override;
    /** Reads localPrService.listPullRequests in place, without a copy. `reader` runs inside the lock of the reads. */
    void read_pull_requests(const std::function<void(const Json& pull_requests)>& reader);
    /** LocalPrStore::list_version. */
    Json list_version();

private:
    Json dispatch(std::string_view name, const Json& args, std::string* identity);
    /** Valid until the next call. */
    const Json& list_pull_requests(std::string* identity);
    Json stored_pull_requests();
    Json list_repositories();
    Json record_external_verification(const Json& id, const Json& verification);
    Json review_work_state();
    store::PushHandoffStore& ledger();

    store::LocalPrStore& store_;
    store::JobStore& jobs_;
    StoreServicesOptions options_;
    std::mutex mutex_;

    struct ListCache {
        Json version;
        std::string settings_key;
        Json value;
        bool filled = false;
    };
    ListCache decided_;
    ListCache stored_;
    std::map<std::string, Json> proposals_;
    std::unique_ptr<store::PushHandoffStore> ledger_;
};

} // namespace revisor::server
