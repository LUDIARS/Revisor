// Domain: review-plan
// Which stages of a review are already done for a head: src/review-stage-progress.mjs.
#pragma once

#include "lapilli/json.hpp"


namespace revisor::worker {

using lapilli::Json;

const Json& review_progress_stages();
const Json& deterministic_review_stages();
bool security_stage_completed(const Json* security);
Json stage_progress_record(const Json* pull_request);
/** reviewedHeadShaOf(pullRequest): the string or null. */
Json reviewed_head_sha_of(const Json* pull_request);
/** withCompletedStage(progress, stage, headSha, at). Throws Error on an unknown stage. */
Json with_completed_stage(const Json* progress, const Json* stage, const Json* head_sha, const Json* at);
bool stage_payload_present(const Json* pull_request, const Json* stage);
/** completedStagesForHead(pullRequest, { headSha, contentUnchanged }): the Set as an array. */
Json completed_stages_for_head(const Json* pull_request, const Json* options);
Json retained_stage_progress(const Json* pull_request, const Json* reused_stages, const Json* head_sha);
Json retained_stage_projection(const Json* pull_request, const Json* reused_stages);
Json stage_progress_from_result(const Json* result, const Json* head_sha, const Json* at);

} // namespace revisor::worker
