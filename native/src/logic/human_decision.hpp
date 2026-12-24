// Domain: local-pr-lifecycle
// src/human-decision.mjs: which holds a person may lift and which are concrete failures.
#pragma once

#include "lapilli/json.hpp"

namespace revisor::logic {

inline constexpr const char* kGeniusHumanDecisionReason = "Genius 判断カードには人間の判断が必要です";

bool has_concrete_review_failure(const lapilli::Json* pull_request);
bool is_sole_genius_human_decision_hold(const lapilli::Json* pull_request);
bool is_human_overrideable_review_hold(const lapilli::Json* pull_request);
bool can_bypass_pre_merge_system_failure(const lapilli::Json* pull_request);
/** approvedPullRequestForManualMerge: the record unchanged, or turned into the Test OK shape. */
lapilli::Json approved_pull_request_for_manual_merge(const lapilli::Json* pull_request);

} // namespace revisor::logic
