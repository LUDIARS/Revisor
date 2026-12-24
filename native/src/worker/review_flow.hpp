// Domain: review-plan
// The pieces of the review flow around src/runner.mjs: the review strategy, the stage progress
// record, the test autofix loop, the control planner (plan advisor), the PR narrative, the
// Elegantia anti-pattern catalog, the Concordia author context and the one-stage review work.
//
// Values keep the JavaScript shapes (camelCase keys, null for null, a missing key for undefined), so
// the runner can hand them around the way runner.mjs does and the parity harness can compare them.
#pragma once

#include "lapilli/json.hpp"
#include "worker/process.hpp"

#include <chrono>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace revisor::worker {

using lapilli::Json;

// ---- small helpers shared by the review flow ----

/** new Date(ms).toISOString(). */
std::string iso_from_ms(long long ms);
/** Date.now(). */
long long now_ms();
/** String#slice(-units) in UTF-16 code units. */
std::string slice_tail_units(const std::string& utf8, std::size_t units);
/** resolveServiceLoopbackUrl(cwd, code): http://127.0.0.1:<catalog port>. Throws RevisorError (CliError). */
std::string resolve_service_loopback_url(const std::string& cwd, const std::string& service_code);

/** A loopback HTTP call (fetch). nullopt with `error` filled when no response came. */
struct HttpAnswer {
    int status = 0;
    std::string body;
};
struct HttpFailure {
    bool timed_out = false;
    std::string message;
};
using HttpTransport = std::function<std::optional<HttpAnswer>(const std::string& method, const std::string& url,
                                                              const std::string& body, std::chrono::milliseconds timeout,
                                                              HttpFailure* failure)>;
/** The default transport (Lapilli's HTTP client, no redirects). */
HttpTransport default_http_transport();

// ---- src/review-strategy.mjs ----

/** codeChangedLines(unifiedDiff). */
int code_changed_lines(const Json* unified_diff);
/** editedDomainCount(analysis). */
int edited_domain_count(const Json* analysis);
/** assertMeaningfulReviewDiff({ changedPaths, unifiedDiff }). Throws Error. */
void assert_meaningful_review_diff(const Json* profile);
/** selectReviewStrategy({ classification, unifiedDiff, analysis, settings }). */
Json select_review_strategy(const Json* classification, const Json* unified_diff, const Json* analysis,
                            const Json* settings);
/** investigationPrompt({ request, analysis, unifiedDiff }). */
std::string investigation_prompt(const Json* request, const Json* analysis, const Json* unified_diff);

// ---- src/review-stage-progress.mjs ----

const Json& review_progress_stages();
const Json& deterministic_review_stages();
bool security_stage_completed(const Json* security);
Json stage_progress_record(const Json* pull_request);
/** reviewedHeadShaOf(pullRequest): the string or null. */
Json reviewed_head_sha_of(const Json* pull_request);
/** withCompletedStage(progress, stage, headSha, at). Throws Error on an unknown stage. */
Json with_completed_stage(const Json* progress, const Json* stage, const Json* head_sha, const Json* at);
bool stage_payload_present(const Json* pull_request, const Json* stage);
/** completedStagesForHead(pullRequest, { headSha, contentUnchanged }): the Set as an array. */
Json completed_stages_for_head(const Json* pull_request, const Json* options);
Json retained_stage_progress(const Json* pull_request, const Json* reused_stages, const Json* head_sha);
Json retained_stage_projection(const Json* pull_request, const Json* reused_stages);
Json stage_progress_from_result(const Json* result, const Json* head_sha, const Json* at);

// ---- src/verification-test-domains.mjs ----

/** verificationTestDomains(currentAnalysis, previousAnalysis). Throws Error. */
Json verification_test_domains(const Json* current_analysis, const Json* previous_analysis);

// ---- src/test-autofix.mjs ----

inline constexpr int kDefaultTestAutofixAttempts = 3;
bool is_test_autofix_enabled(const Json* plan);
/** buildTestAutofixPrompt({ request, ci, attempt, maxAttempts }). */
std::string build_test_autofix_prompt(const Json* request, const Json* ci, const Json* attempt, const Json* max_attempts);
/** repair({ ci, attempt, maxAttempts }) → { ok, changed, stdout, ... }. */
using AutofixRepair = std::function<Json(const Json& ci, int attempt, int max_attempts)>;
using AutofixTests = std::function<Json()>;
/** runTestAutofixLoop({ initialCi, repair, runTests, maxAttempts }). */
Json run_test_autofix_loop(const Json& initial_ci, const AutofixRepair& repair, const AutofixTests& run_tests,
                           int max_attempts = kDefaultTestAutofixAttempts);

// ---- src/plan-advisor.mjs ----

const Json& plan_advisors();
/** resolveAugurCli(augurFolder). Throws Error / an access error. */
std::string resolve_augur_cli(const Json* augur_folder);
/** advisorRequest({ request, plan, testCases }). */
Json advisor_request(const Json* request, const Json* plan, const Json* test_cases);
/** parseAdvisorObjects(text): the balanced top-level objects. */
std::vector<std::string> parse_advisor_objects(const Json* text);
/** parseAdvisorResponse(text). Throws Error. */
Json parse_advisor_response(const Json* text);
/** advisorPrompt(payload). */
std::string advisor_prompt(const Json& payload);
/** A review call: the options object a JS runReview receives → its result. */
using ReviewCall = std::function<Json(const Json& options)>;
/** A process call: runProcess({ command, args, cwd, stdin, timeoutMs }) → its result object. */
using ProcessCall = std::function<Json(const Json& options)>;
ProcessCall default_process_call();
/** advisePlan(input) with input { advisor, plan, request, testCases, cwd, augurFolder, reviewer, leakageClear }. */
Json advise_plan(const Json& input, const ReviewCall& run_review, const ProcessCall& execute);

// ---- src/pr-narrative.mjs ----

std::string narrative_prompt(const Json* pull_request, const Json* commit_subjects, const Json* diff_text);
/** sanitizeTitle(value): the string or null. */
Json sanitize_title(const Json* value);
Json sanitize_explanation(const Json* value);
/** parseNarrative(text): { title, explanation } or null. */
Json parse_narrative(const Json* text);
/** applyNarrativeToBody(body, { explanation, previousTitle }). */
std::string apply_narrative_to_body(const Json* body, const Json* explanation, const Json* previous_title);
/** reconcileNarrative({ pullRequest, commitSubjects, diffText, reviewer, cwd, review }): { title, body } or null. */
Json reconcile_narrative(const Json* pull_request, const Json* commit_subjects, const Json* diff_text, const Json* reviewer,
                         const Json* cwd, const ReviewCall& review);
using CommitSubjectsLoader = std::function<Json(const std::string& cwd, const Json& merge_base)>;
CommitSubjectsLoader default_commit_subjects_loader();
/** reconcileNarrativeForReview(input): input { request, diffText, leakage, reviewer, cwd, mergeBase, enabled }. */
Json reconcile_narrative_for_review(const Json& input, const ReviewCall& review,
                                    const std::function<void(const Json&)>* on_reconciled,
                                    const CommitSubjectsLoader& load_commit_subjects);

// ---- src/elegantia-antipatterns.mjs ----

/** normalizeAntipattern(value): { id, title, detect, fix } or null. */
Json normalize_antipattern(const Json* value);
struct ElegantiaCacheEntry {
    Json items;
    Json skipped;
    std::string fetched_at;
    long long stored_at = 0;
};
using ElegantiaCache = std::vector<std::pair<std::string, ElegantiaCacheEntry>>;
/** The process-lifetime cache fetchElegantiaAntipatterns uses by default. */
ElegantiaCache& default_elegantia_cache();
struct ElegantiaFetch {
    std::string cwd;
    std::optional<std::string> base_url;
    long long timeout_ms = 1'500;
    long long fresh_ms = 5 * 60'000;
    ElegantiaCache* cache = nullptr;        // nullptr: the default cache
    std::function<long long()> clock;       // empty: Date.now()
    std::optional<HttpTransport> transport; // empty: the default transport; set but empty: "fetch is unavailable"
    bool fetch_available = true;
};
/** fetchElegantiaAntipatterns(options): never throws. */
Json fetch_elegantia_antipatterns(const ElegantiaFetch& options);

// ---- src/concordia-context.mjs ----

/** optionalConcordiaUrl(cwd, enabled). */
std::optional<std::string> optional_concordia_url(const std::string& cwd, const Json* enabled);
/** loadConcordiaContext({ baseUrl, repository, headRef, transport }): the context or null. */
Json load_concordia_context(const std::optional<std::string>& base_url, const Json* repository, const Json* head_ref,
                            const HttpTransport& transport);
/** targetDomainQuestion(repository, number). */
std::string target_domain_question(const Json* repository, const Json* number);

// ---- src/review-work.mjs ----

/** REVIEW_WORK_STAGES values. */
namespace review_work_stage {
inline constexpr const char* analyze = "anatomia";
inline constexpr const char* initial_analyze = "anatomia_initial";
inline constexpr const char* test = "registered_tests";
inline constexpr const char* review = "reviewer";
inline constexpr const char* security = "security";
} // namespace review_work_stage

/** A stage-progress event ({ type: "stage-start" | "ci-start" | "ci-result", check }). */
using ProgressCall = std::function<void(const Json& event)>;
/** The stage operations a review uses. Each takes the JS options object of its Node counterpart. */
struct StageOperations {
    std::function<Json(const Json& options)> analyze;
    std::function<Json(const Json& options)> initial_analyze;
    /** runTests(options) with onCheckStarted / onCheckResult as the two callbacks. */
    std::function<Json(const Json& options, const std::function<void(const Json&)>& on_check_started,
                       const std::function<void(const Json&)>& on_check_result)>
        run_tests;
    std::function<Json(const Json& options)> review;
    std::function<Json(const Json& options)> security;
};
/** The operations of a worker that runs them itself (anatomia.mjs, praesidium-ci.mjs, reviewer.mjs, security-scan.mjs). */
StageOperations default_stage_operations();
/** The analyzePr options object → AnalyzePrOptions and the call. */
Json analyze_pr_from_options(const Json& options);
/** runSecurePlannedTests(options) for a JS options object. */
Json run_planned_tests_from_options(const Json& options, const std::function<void(const Json&)>& on_check_started,
                                    const std::function<void(const Json&)>& on_check_result);
/** runReviewer(options) for a JS options object. */
Json run_reviewer_from_options(const Json& options);
/** runSecurityScan(options) for a JS options object. */
Json run_security_scan_from_options(const Json& options);

/** runReviewWork(work, { ...operations, forcedReviewModel, forcedReviewEffort, onProgress }). */
Json run_review_work(const Json& work, const StageOperations& operations, const std::function<std::string()>& forced_model,
                     const std::function<std::string()>& forced_effort, const ProgressCall& on_progress);

} // namespace revisor::worker
