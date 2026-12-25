// Domain: review-plan
// Which review a change gets, by its size and its domains: src/review-strategy.mjs.
#pragma once

#include "lapilli/json.hpp"

#include <string>

namespace revisor::worker {

using lapilli::Json;

/** codeChangedLines(unifiedDiff). */
int code_changed_lines(const Json* unified_diff);
/** editedDomainCount(analysis). */
int edited_domain_count(const Json* analysis);
/** assertMeaningfulReviewDiff({ changedPaths, unifiedDiff }). Throws Error. */
void assert_meaningful_review_diff(const Json* profile);
/** selectReviewStrategy({ classification, unifiedDiff, analysis, settings }). */
Json select_review_strategy(const Json* classification, const Json* unified_diff, const Json* analysis,
                            const Json* settings);
/** investigationPrompt({ request, analysis, unifiedDiff }). */
std::string investigation_prompt(const Json* request, const Json* analysis, const Json* unified_diff);

} // namespace revisor::worker
