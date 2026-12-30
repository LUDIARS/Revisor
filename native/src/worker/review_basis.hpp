// Domain: review-gate
// @spec review-gate — 審査の土台の版
// Under which rules and which tests a review was made: versions that change when, and only when, the ones in force do.
// They let a reader see that a result was made under other rules than today's. No verdict depends on them.
#pragma once

#include "lapilli/json.hpp"

#include <string>

namespace revisor::worker {

/**
 * Raise it by one with a change of code after which a review could end differently for the same change: the gate, the
 * plan of a review, the risk score.
 */
inline constexpr int kReviewRulesRevision = 1;

/** What is applied while a review runs: only another review takes a change of it in. */
std::string review_policy_version(const lapilli::Json& settings);
/** What is applied each time a result is read (pr_disposition.hpp): a change of it needs no other review. */
std::string decision_policy_version(const lapilli::Json& settings);
/** The registered tests of the repository; nullptr when it has none. The tests inside the head are the head's version. */
std::string test_definition_version(const lapilli::Json* test_cases);

/**
 * The basis of the review that `job` begins: { attemptId, headSha, reviewPolicyVersion, testDefinitionVersion,
 * reusedStages }. A stage that is taken over from an earlier review keeps the version it was made under, from
 * `previous` (the pull request's basis so far); null when that is not known.
 */
lapilli::Json review_basis(const lapilli::Json& settings, const lapilli::Json& job, const lapilli::Json* previous);

} // namespace revisor::worker
