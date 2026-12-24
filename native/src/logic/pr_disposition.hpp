// Domain: local-pr-lifecycle
// src/pr-disposition.mjs and src/auto-merge.mjs: the board's decision for each PR.
#pragma once

#include "lapilli/json.hpp"

#include <string>

namespace revisor::logic {

/** DECISION_STATES as JSON. */
const lapilli::Json& decision_states();
/** decidePullRequest(pullRequest, settings); settings nullptr = undefined. */
lapilli::Json decide_pull_request(const lapilli::Json& pull_request, const lapilli::Json* settings);
/** compareByBoardPriority(left, right) as the number the comparator returns. */
double compare_by_board_priority(const lapilli::Json& left, const lapilli::Json& right);
lapilli::Json decide_pull_requests(const lapilli::Json& pull_requests, const lapilli::Json* settings);
/** autoMergeDecision(pullRequest, settings): {merge, reason}. */
lapilli::Json auto_merge_decision(const lapilli::Json& pull_request, const lapilli::Json* settings);
/** autoMergeRecord({merged, reason, now}) with `at` already read from the clock. */
lapilli::Json auto_merge_record(const lapilli::Json* merged, const lapilli::Json* reason, const std::string& at);

} // namespace revisor::logic
