// Domain: review-plan
// What the reviewer is asked and how its antipattern answers are read: src/reviewer-prompt.mjs and
// src/antipattern-review.mjs.
#pragma once

#include "lapilli/json.hpp"

#include <string>

namespace revisor::worker {

using lapilli::Json;

/** domainInstruction({ analysis, docsOnly, docsOrConfigOnly, codeDomainRequired }) from the object given. */
std::string domain_instruction(const Json& input);
/** buildReviewerPrompt(input). */
std::string build_reviewer_prompt(const Json& input);
std::string antipattern_instruction(const Json* perspective);
Json antipattern_findings(const Json* reviewer_output, const Json* perspective);
Json antipattern_report_block(const Json* perspective, const Json* reviewer_output);

} // namespace revisor::worker
