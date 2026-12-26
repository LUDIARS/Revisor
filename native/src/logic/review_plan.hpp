// Domain: review-plan
// src/review-plan.mjs: which review stages a change gets, and what an advisor may change.
//
// Plans are JSON records (stored on every PR), so the functions take and return JSON with
// the Node code's key order. A `const Json*` of nullptr is undefined.
#pragma once

#include "lapilli/json.hpp"

#include <string_view>

namespace revisor::logic {

/** REVIEW_STAGES as JSON ({id,label,mandatory} in order). */
const lapilli::Json& review_stages();
/** STAGE_IDS. */
const lapilli::Json& stage_ids();

bool is_mandatory_stage(const lapilli::Json* id);
/** hasExecutableChange(classification). */
bool has_executable_change(const lapilli::Json& classification);
/** planReview({classification, testCases}). */
lapilli::Json plan_review(const lapilli::Json& classification, const lapilli::Json* test_cases);
lapilli::Json apply_cost_validation_mode(const lapilli::Json& plan, const lapilli::Json* mode);
/** planVerification(input). */
lapilli::Json plan_verification(const lapilli::Json& input);
/** reviewTier(plan); throws Error for a plan without a valid tier. */
std::string review_tier(const lapilli::Json* plan);
bool stage_enabled(const lapilli::Json* plan, std::string_view id);
bool code_analysis_gating(const lapilli::Json* plan);
lapilli::Json selected_test_cases(const lapilli::Json* plan, const lapilli::Json& test_cases);
lapilli::Json skipped_test_outcomes(const lapilli::Json* plan);
lapilli::Json apply_advised_plan(const lapilli::Json& plan, const lapilli::Json* advice);

} // namespace revisor::logic
