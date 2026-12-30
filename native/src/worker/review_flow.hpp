// Domain: review-plan
// The pieces of the review flow around src/runner.mjs: the review strategy, the stage progress
// record, the test autofix loop, the control planner (plan advisor), the PR narrative, the
// Elegantia anti-pattern catalog, the Concordia author context and the one-stage review work.
//
// Values keep the JavaScript shapes (camelCase keys, null for null, a missing key for undefined), so
// the runner can hand them around the way runner.mjs does and the parity harness can compare them.
#pragma once

#include "worker/concordia_context.hpp"
#include "worker/elegantia_antipatterns.hpp"
#include "worker/loopback_http.hpp"
#include "worker/plan_advisor.hpp"
#include "worker/pr_narrative.hpp"
#include "worker/review_stage_progress.hpp"
#include "worker/review_strategy.hpp"
#include "worker/review_work.hpp"
#include "worker/test_autofix.hpp"
