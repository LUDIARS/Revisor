// Domain: review-plan
// Stage 5b, second half: the review worker's tools that are not registered tests.
//   src/anatomia.mjs, src/project-orphans.mjs, src/anatomia-review-gate.mjs  (Anatomia as a Node child)
//   src/security-scan.mjs                                                   (codex-security)
//   src/reviewer.mjs, src/codex-runtime.mjs, src/claude-capacity.mjs,
//   src/forced-review-model.mjs, src/reviewer-failure.mjs                   (the LLM reviewer launch)
//   src/reviewer-prompt.mjs, src/antipattern-review.mjs, src/review-report.mjs (what goes in and out)
// Process results are the objects src/process.mjs returns: {ok, stdout, stderr, exitCode[, timedOut]}.
// Errors are std::runtime_error ("Error"), js::ThrownError (TypeError) or RevisorError (ThrownError
// named "RevisorError"), with Node's messages.
#pragma once

#include "lapilli/json.hpp"
#include "worker/process.hpp"

#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace revisor::worker {

using lapilli::Json;

/** A ProcessResult as the object Node's runProcess resolves with. */
Json process_result_json(const ProcessResult& result);

// ---- Anatomia ----

/** analysisEnv(extra): this process's environment, ANATOMIA_LLM_MODEL from REVISOR_ANATOMIA_MODEL || "sonnet", then extra. */
EnvList anatomia_analysis_env(const EnvList& extra = {});
/** ensureInitialAnalysis({ cliPath, repoPath, repository }) → { project, analysis }. */
Json ensure_initial_analysis(const std::string& cli_path, const std::string& repo_path, const std::string& repository);

struct AnalyzePrOptions {
    std::string cli_path;
    std::string cwd;
    std::string base;
    bool enforce_dual_layer_domain_gate = false;
    bool include_project_orphans = false;
};
/** analyzePr(options): the parsed `pr-review` verdict (projectOrphans added on request). */
Json analyze_pr(const AnalyzePrOptions& options);
/** analyzeProjectOrphans({ cliPath, cwd, env }): never throws. */
Json analyze_project_orphans(const std::string& cli_path, const std::string& cwd, const EnvList& env);

/** evaluateAnatomiaReviewGate({ analysis, cliPath, plan, classification }). */
/** cli_path / plan: nullptr is undefined (left out). */
Json evaluate_anatomia_review_gate(const Json& analysis, const Json* cli_path, const Json* plan, const Json* classification);
using AnatomiaResolver = std::function<std::string(const Json& anatomia_folder)>;
using AnatomiaAnalyzer = std::function<Json(const std::string& cli_path, const std::string& cwd, const std::string& base)>;
/** runAnatomiaReviewGate({ enabled, resolveCli, analyze, anatomiaFolder, cwd, base, plan, classification }). */
Json run_anatomia_review_gate(const Json* enabled, const AnatomiaResolver& resolve_cli, const AnatomiaAnalyzer& analyze,
                              const Json& anatomia_folder, const std::string& cwd, const std::string& base,
                              const Json* plan, const Json* classification);

// ---- codex-security ----

Json skipped_security_scan(const std::string& reason);
/** runSecurityScan({ worktreePath, diffBase, settings, timeoutMs }). */
Json run_security_scan(const std::string& worktree_path, const std::string& diff_base, const Json& settings,
                       long long timeout_ms = 30LL * 60'000);

// ---- codex runtime (src/codex-runtime.mjs) ----

/** codexRuntimeConfig(env) → { runtime, distro, user, binary }. */
Json codex_runtime_config(const EnvList& env);
std::string codex_sandbox_mode(const EnvList& env);
std::vector<std::string> codex_sandbox_args(bool read_only, const EnvList& env, const std::string& platform);
std::string windows_path_to_wsl_path(const std::string& windows_path);
std::string quote_wsl_binary(const std::string& binary);
std::string posix_shell_quote(const std::string& value);
EnvList wsl_launcher_env(const EnvList& env);
/** buildWslCodexArgs({ args, cwd, config, sharedCliPath }); an empty sharedCliPath is the Lapilli one-shot cli.js. */
std::vector<std::string> build_wsl_codex_args(const std::vector<std::string>& args, const std::string& cwd,
                                              const Json& config, const std::string& shared_cli_path = "");
std::vector<std::string> resolve_wsl_model_args(const std::vector<std::string>& args, const EnvList& env);
/** runCodexAwareCli({ name, args, cwd, stdin, timeoutMs, env }, { platform }). */
Json run_codex_aware_cli(const std::string& name, const std::vector<std::string>& args, const std::string& cwd,
                         const std::string& stdin_data, long long timeout_ms, const std::optional<EnvList>& env,
                         const std::string& platform = "");

// ---- the reviewer (src/reviewer.mjs and its helpers) ----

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

// ---- the prompt and the report ----

/** domainInstruction({ analysis, docsOnly, docsOrConfigOnly, codeDomainRequired }) from the object given. */
std::string domain_instruction(const Json& input);
/** buildReviewerPrompt(input). */
std::string build_reviewer_prompt(const Json& input);
std::string antipattern_instruction(const Json* perspective);
Json antipattern_findings(const Json* reviewer_output, const Json* perspective);
Json antipattern_report_block(const Json* perspective, const Json* reviewer_output);

Json redacted_reviewer_output(const Json* value);
Json review_block_lines(const Json* ci);
/** createReviewReport({ attemptId, headSha, at, content }). */
Json create_review_report(const Json& input);
/** updateReviewReport(report, entry, { attemptId, headSha }). */
Json update_review_report(const Json* report, const Json* entry, const Json* options);
Json review_report_entry(const Json* stage, const Json* payload);
Json final_review_report_entry(const Json* result, const Json* error);

} // namespace revisor::worker
