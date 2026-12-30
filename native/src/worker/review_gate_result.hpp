// Domain: review-plan
// The answer of a review: every finding put before the gate, and the result that is stored.
#pragma once

#include "lapilli/json.hpp"


namespace revisor::worker {

using lapilli::Json;

/** The analysis kept in the previous review, or null when it is not complete. */
Json previous_analysis(const Json* previous_review);
/** buildGateResult(input) with JS's destructuring defaults: a missing key is undefined. */
Json build_gate_result(const Json& input, const Json& env);
/** The result of a review that Anatomia's gate stopped before the reviewer started. */
Json build_anatomia_blocked_result(Json input, const Json& env);

} // namespace revisor::worker
