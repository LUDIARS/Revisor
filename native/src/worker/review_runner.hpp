// Domain: review-plan
// src/runner.mjs: one local pull-request review, from the submitted diff to the gate result.
//
// The Node runner awaits some stages together (Promise.all); this port runs them one after
// the other in the same order of appearance. The result and every checkpoint are the same.
#pragma once

#include "cli/context.hpp"
#include "lapilli/json.hpp"
#include "worker/review_flow.hpp"

#include <functional>
#include <string>

namespace revisor::worker {

using lapilli::Json;

/** A callback that takes one JS object (a checkpoint, a progress record, a narrative). */
using RecordCall = std::function<void(const Json& record)>;
/** runTests(options) with onCheckStarted / onCheckResult. */
using TestsCall = std::function<Json(const Json& options, const RecordCall& on_started, const RecordCall& on_result)>;
/** scheduleWork(work, { priority, reviewLane, onProgress }). */
using ScheduleCall = std::function<Json(const Json& work, const Json& options, const ProgressCall& on_progress)>;

/**
 * Runs two independent pieces of work at the same time and returns when both have ended. The first one's
 * error comes out before the second one's.
 */
void run_side_by_side(const std::function<void()>& first, const std::function<void()>& second);

struct RunnerDeps {
    std::string cwd;
    cli::Env env;
    long long reviewer_timeout_ms = 30LL * 60'000;
    double complexity_drop_threshold = 10;
    ReviewCall run_review;
    std::function<Json(const Json& options)> run_security;
    TestsCall run_tests;
    std::function<Json(const Json& options)> analyze;
    std::function<Json(const Json& options)> initial_analyze;
    /** Runs the initial analysis and the base's; empty: run_side_by_side. */
    std::function<void(const std::function<void()>& first, const std::function<void()>& second)> run_both;
    /** Empty: no worker pool (the stages run in this process). */
    ScheduleCall schedule_work;
    std::function<void(const std::string& repo_path, const std::function<void()>& operation)> mutate_worktrees;
    HttpTransport transport;
    RecordCall on_review_stage_completed;
    RecordCall on_review_stage_started;
    RecordCall on_review_ci_started;
    RecordCall on_review_ci_result;
    RecordCall on_narrative_reconciled;
    /** LocalPrReporter::review_step: where the review is. Empty: nobody asks. */
    RecordCall on_review_step;
    std::function<Json(const std::string& cwd)> fetch_antipatterns;
};

/** createPrReviewRunner's defaults: the real stages, this process's environment. */
RunnerDeps default_runner_deps(const std::string& cwd);

/** runReviewWithCapacityFallback(options, execute, { forcedModel }). */
Json run_review_with_capacity_fallback(const Json& options, const ReviewCall& execute, const Json* forced_model);

/** createPrReviewRunner(deps)(request): the gate result. Throws js::ThrownError like the Node runner. */
Json run_pr_review(const RunnerDeps& deps, const Json& request);

} // namespace revisor::worker
