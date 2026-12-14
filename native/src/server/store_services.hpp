// The services the native server answers from the state DB (stage 4d): the read and record parts
// of LocalPrService (src/local-pr-service.mjs), the job queue's state, the review-work view's
// worker state file (src/review-work-state.mjs without KVS), the push handoff ledger, and the
// repositories' refactoring proposals (src/refactoring-proposal*.mjs).
//
// Everything that runs git, a review, a merge or a release (submit, merge, retry, close, promote,
// register, releases, diffs, changes, service versions, sweep, publish-pending, quizzes) comes in
// stage 5/6; until then those calls fail with "<name> is not available in the native server yet."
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
};

class StoreServices final : public Services {
public:
    StoreServices(store::LocalPrStore& store, store::JobStore& jobs, StoreServicesOptions options);
    ~StoreServices() override;

    [[nodiscard]] bool has(std::string_view name) override;
    Json call(std::string_view name, const Json& args, std::string* identity = nullptr) override;

private:
    Json dispatch(std::string_view name, const Json& args, std::string* identity);
    Json list_pull_requests(std::string* identity);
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
