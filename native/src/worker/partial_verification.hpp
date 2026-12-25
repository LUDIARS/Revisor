// Domain: review-plan
// A review that runs again only the checks that were asked for: runPartialVerification of src/runner.mjs.
#pragma once

#include "lapilli/json.hpp"
#include "worker/plan_advisor.hpp"
#include "worker/review_steps.hpp"
#include "worker/workspace.hpp"

#include <functional>
#include <optional>
#include <string>

namespace revisor::worker {

using lapilli::Json;

/** Records a finished stage. */
using Checkpoint = std::function<void(const std::string& stage, const Json& payload)>;

struct PartialInput {
    const Json* request = nullptr;
    Json submitted;
    const Json* settings = nullptr;
    const Worktrees* worktrees = nullptr;
    std::optional<std::string> anatomia_cli_path;
    Json env;
    std::function<Json(const Json&)> run_security;
    double complexity_drop_threshold = 10;
    std::function<Json(const Json&)> analyze;
    std::function<Json(const Json&)> run_tests;
    Checkpoint checkpoint;
    ReviewCall run_review;
    long long reviewer_timeout_ms = 0;
    std::string repo_path;
    /** Never null; it outlives the call. */
    const StepReport* steps = nullptr;
    TestSteps* test_steps = nullptr;
};

/** runPartialVerification(input): the gate result, with the stages that did not run taken from before. */
Json run_partial_verification(PartialInput input);

} // namespace revisor::worker
