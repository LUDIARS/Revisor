// Domain: review-plan
// A reviewer that is out of capacity hands its work to the other one: runReviewWithCapacityFallback of
// src/runner.mjs.
#pragma once

#include "lapilli/json.hpp"
#include "worker/plan_advisor.hpp"


namespace revisor::worker {

using lapilli::Json;

/** runReviewWithCapacityFallback(options, execute, { forcedModel }). */
Json run_review_with_capacity_fallback(const Json& options, const ReviewCall& execute, const Json* forced_model);

} // namespace revisor::worker
