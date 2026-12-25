// Domain: review-plan
// The advisor that may trim a review plan: src/plan-advisor.mjs.
#pragma once

#include "lapilli/json.hpp"

#include <functional>
#include <string>
#include <vector>

namespace revisor::worker {

using lapilli::Json;

const Json& plan_advisors();
/** resolveAugurCli(augurFolder). Throws Error / an access error. */
std::string resolve_augur_cli(const Json* augur_folder);
/** advisorRequest({ request, plan, testCases }). */
Json advisor_request(const Json* request, const Json* plan, const Json* test_cases);
/** parseAdvisorObjects(text): the balanced top-level objects. */
std::vector<std::string> parse_advisor_objects(const Json* text);
/** parseAdvisorResponse(text). Throws Error. */
Json parse_advisor_response(const Json* text);
/** advisorPrompt(payload). */
std::string advisor_prompt(const Json& payload);
/** A review call: the options object a JS runReview receives → its result. */
using ReviewCall = std::function<Json(const Json& options)>;
/** A process call: runProcess({ command, args, cwd, stdin, timeoutMs }) → its result object. */
using ProcessCall = std::function<Json(const Json& options)>;
ProcessCall default_process_call();
/** advisePlan(input) with input { advisor, plan, request, testCases, cwd, augurFolder, reviewer, leakageClear }. */
Json advise_plan(const Json& input, const ReviewCall& run_review, const ProcessCall& execute);

} // namespace revisor::worker
