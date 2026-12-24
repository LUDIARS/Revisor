// Domain: review-gate
// src/merge-risk.mjs: whether a person must run the change, and how risky merging it is.
#pragma once

#include "lapilli/json.hpp"

namespace revisor::logic {

inline constexpr const char* kRuntimeCheckMarker = "REVISOR_NEEDS_RUNTIME_CHECK";

/** riskBandOf(score): {band, label, max} (max Infinity writes as null, as JSON.stringify does). */
lapilli::Json risk_band_of(double score);
lapilli::Json assess_runtime_verification(const lapilli::Json& input);
lapilli::Json assess_merge_risk(const lapilli::Json& input);
/** effectiveMergeRisk(pullRequest): the stored risk, or it replayed over an external verification. */
lapilli::Json effective_merge_risk(const lapilli::Json* pull_request);

} // namespace revisor::logic
