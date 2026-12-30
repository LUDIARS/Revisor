// Domain: review-report
// The review report kept with a pull request: src/review-report.mjs.
#pragma once

#include "lapilli/json.hpp"

#include <string>

namespace revisor::worker {

using lapilli::Json;

Json redacted_reviewer_output(const Json* value);
Json review_block_lines(const Json* ci);
/** createReviewReport({ attemptId, headSha, at, content }). */
Json create_review_report(const Json& input);
/** updateReviewReport(report, entry, { attemptId, headSha }). */
Json update_review_report(const Json* report, const Json* entry, const Json* options);
Json review_report_entry(const Json* stage, const Json* payload);
Json final_review_report_entry(const Json* result, const Json* error);

} // namespace revisor::worker
