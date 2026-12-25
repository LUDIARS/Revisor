// Domain: review-plan
// The launch of the LLM reviewer: src/reviewer.mjs, src/claude-capacity.mjs, src/forced-review-model.mjs
// and src/reviewer-failure.mjs.
#pragma once

#include "lapilli/json.hpp"
#include "worker/process.hpp"

#include <optional>
#include <string>

namespace revisor::worker {

using lapilli::Json;

std::string model_for_purpose(const std::string& reviewer_id, const std::string& purpose = "review");
struct InvocationOptions {
    bool read_only = false;
    std::string purpose = "review";
    std::string effort = "medium";
    std::optional<std::string> session_id;
    Json forced_model = "";
    std::optional<EnvList> env;
    std::string platform;
};
/** reviewerInvocation(reviewer, options) → { name, args }. */
Json reviewer_invocation(const std::string& reviewer, const InvocationOptions& options);
std::string reviewer_for_provider(const Json* provider, const std::string& fallback_reviewer, bool opposite_model_review_enabled);
std::string alternate_reviewer(const std::string& reviewer);
bool reviewer_capacity_unavailable(const Json& result);
/** forcedReviewerFor(model): "claude-opus", "codex-sol" or nullopt. */
std::optional<std::string> forced_reviewer_for(const Json* model);
/** configuredForcedReviewModel(env): the stored forcedReviewModel normalized, "" when unreadable. */
std::string configured_forced_review_model(const EnvList& env);
/** configuredForcedReviewEffort(env): "low" / "medium" / "high", "" when unset or unreadable. */
std::string configured_forced_review_effort(const EnvList& env);

/** claudeSessionLogPath({ cwd, sessionId, home }). */
std::string claude_session_log_path(const std::string& cwd, const std::string& session_id, const std::string& home);
bool claude_session_capacity_unavailable(const std::string& cwd, const std::string& session_id, const std::string& home);
/** os.homedir() of this process. */
std::string home_directory();

struct ReviewerRun {
    Json reviewer;  // string; null in the auxiliary default ("codex-sol")
    std::string cwd;
    std::string prompt;
    long long timeout_ms = 0;
    bool read_only = false;
    std::string purpose = "review";
    std::string effort = "medium";
    Json forced_model = "";
    std::string forced_effort;
};
/** runReviewer(options): the process result ({…, reviewer} for the auxiliary purpose). */
Json run_reviewer(const ReviewerRun& options);

/** reviewerFailureSummary(stage, result). */
Json reviewer_failure_summary(const Json* stage, const Json* result);
/** reviewerFailureError(stage, result): logs the summary, returns the error message. */
std::string reviewer_failure_error(const Json* stage, const Json* result);

} // namespace revisor::worker
