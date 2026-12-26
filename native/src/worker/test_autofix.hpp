// Domain: review-plan
// The repair loop for failing tests (src/test-autofix.mjs) and the domains its tests cover
// (src/verification-test-domains.mjs).
#pragma once

#include "lapilli/json.hpp"

#include <functional>
#include <string>

namespace revisor::worker {

using lapilli::Json;

/** verificationTestDomains(currentAnalysis, previousAnalysis). Throws Error. */
Json verification_test_domains(const Json* current_analysis, const Json* previous_analysis);

// ---- src/test-autofix.mjs ----

inline constexpr int kDefaultTestAutofixAttempts = 3;
bool is_test_autofix_enabled(const Json* plan);
/** buildTestAutofixPrompt({ request, ci, attempt, maxAttempts }). */
std::string build_test_autofix_prompt(const Json* request, const Json* ci, const Json* attempt, const Json* max_attempts);
/** repair({ ci, attempt, maxAttempts }) → { ok, changed, stdout, ... }. */
using AutofixRepair = std::function<Json(const Json& ci, int attempt, int max_attempts)>;
using AutofixTests = std::function<Json()>;
/** runTestAutofixLoop({ initialCi, repair, runTests, maxAttempts }). */
Json run_test_autofix_loop(const Json& initial_ci, const AutofixRepair& repair, const AutofixTests& run_tests,
                           int max_attempts = kDefaultTestAutofixAttempts);

} // namespace revisor::worker
