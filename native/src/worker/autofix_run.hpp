// Domain: review-plan
// The repair of failing tests inside a review: the model edits the worktree, and what it added is checked
// before the tests run again.
#pragma once

#include "lapilli/json.hpp"
#include "worker/plan_advisor.hpp"

#include <functional>
#include <string>

namespace revisor::worker {

using lapilli::Json;

struct AutofixInput {
    Json request;
    Json reviewer;
    const Json* forced_review_model = nullptr;
    std::string worktree_path;
    std::string merge_base;
    Json initial_ci;
    Json test_options; // { worktreePath, mergeBase, testCases, plan, targetDomains, augurFolder, anatomiaFolder, env }
    ReviewCall run_review;
    std::function<Json(const Json&)> run_tests;
    long long reviewer_timeout_ms = 0;
};

/** autofixFailingTests(input): the loop's outcome with the reviewer that ended it. */
Json autofix_failing_tests(const AutofixInput& input);
/** Runs the tests of the plan as it is after the repair. Throws Error when they fail. */
Json verify_autofix_plan(const Json& options, const std::function<Json(const Json&)>& run_tests);
/** The uncommitted diff and the untracked files' hashes as one text. */
std::string worktree_change_fingerprint(const std::string& cwd);
/** What a person is asked when the repair ended with `status`. */
std::string test_autofix_human_question(const Json* status);

} // namespace revisor::worker
