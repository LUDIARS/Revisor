// Domain: review-plan
// One stage of a review, by its options: src/review-work.mjs.
#pragma once

#include "lapilli/json.hpp"

#include <functional>
#include <string>

namespace revisor::worker {

using lapilli::Json;

/** REVIEW_WORK_STAGES values. */
namespace review_work_stage {
inline constexpr const char* analyze = "anatomia";
inline constexpr const char* initial_analyze = "anatomia_initial";
inline constexpr const char* test = "registered_tests";
inline constexpr const char* review = "reviewer";
inline constexpr const char* security = "security";
} // namespace review_work_stage

/** A stage-progress event ({ type: "stage-start" | "ci-start" | "ci-result", check }), or, without a Node counterpart,
 * { type: "test-unit", unit } (test_units.hpp). */
using ProgressCall = std::function<void(const Json& event)>;
/** What the registered tests tell while they run: onCheckStarted, onCheckResult and CheckOptions::on_unit. */
struct TestCalls {
    std::function<void(const Json& check)> on_check_started;
    std::function<void(const Json& check)> on_check_result;
    std::function<void(const Json& unit)> on_unit;
};
/** The same as stage-progress events. `on_progress` must outlive it. */
TestCalls test_progress(const ProgressCall& on_progress);
/** runTests(options) */
using TestsCall = std::function<Json(const Json& options, const TestCalls& calls)>;
/** The stage operations a review uses. Each takes the JS options object of its Node counterpart. */
struct StageOperations {
    std::function<Json(const Json& options)> analyze;
    std::function<Json(const Json& options)> initial_analyze;
    TestsCall run_tests;
    std::function<Json(const Json& options)> review;
    std::function<Json(const Json& options)> security;
};
/** The operations of a worker that runs them itself (anatomia.mjs, praesidium-ci.mjs, reviewer.mjs, security-scan.mjs). */
StageOperations default_stage_operations();
/** The analyzePr options object → AnalyzePrOptions and the call. */
Json analyze_pr_from_options(const Json& options);
/** runSecurePlannedTests(options) for a JS options object. */
Json run_planned_tests_from_options(const Json& options, const TestCalls& calls);
/** runReviewer(options) for a JS options object. */
Json run_reviewer_from_options(const Json& options);
/** runSecurityScan(options) for a JS options object. */
Json run_security_scan_from_options(const Json& options);

/** runReviewWork(work, { ...operations, forcedReviewModel, forcedReviewEffort, onProgress }). */
Json run_review_work(const Json& work, const StageOperations& operations, const std::function<std::string()>& forced_model,
                     const std::function<std::string()>& forced_effort, const ProgressCall& on_progress);

} // namespace revisor::worker
