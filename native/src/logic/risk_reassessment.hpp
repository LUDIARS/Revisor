// Domain: review-gate
// src/risk-reassessment.mjs, the decisions without the store: which action a PR's risk calls
// for, and the projections a review writes. The store-locked cycle moves with the store (stage 3).
#pragma once

#include "lapilli/json.hpp"

#include <string>

namespace revisor::logic {

inline constexpr int kRiskReassessmentThreshold = 100;

/** riskReassessmentAction(pr, enabled): "none" | "hold" | "clear" | "retry". */
std::string risk_reassessment_action(const lapilli::Json* pull_request, const lapilli::Json* enabled);
/** resetRiskCycleProjection(). */
lapilli::Json reset_risk_cycle_projection();
/** completedRiskCycle(pr, job, failed). */
lapilli::Json completed_risk_cycle(const lapilli::Json* pull_request, const lapilli::Json* job, const lapilli::Json* failed);

} // namespace revisor::logic
