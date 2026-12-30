// Domain: review-plan
// Which stages a re-review runs again: src/retry-review.mjs.
#pragma once

#include "lapilli/json.hpp"


namespace revisor::worker {

using lapilli::Json;

Json failed_verification_targets(const Json* pull_request);
/** retryReviewScope(pullRequest, currentHeadSha, { reviewedContentUnchanged }). */
Json retry_review_scope(const Json* pull_request, const Json* current_head_sha, const Json* options);
bool conflict_resolution_after_review(const Json* pull_request);

} // namespace revisor::worker
