// Domain: review-plan
#include "worker/partial_verification.hpp"

#include "common/js_json.hpp"
#include "common/js_ops.hpp"
#include "common/js_string.hpp"
#include "logic/leakage.hpp"
#include "logic/merge_risk.hpp"
#include "logic/review_gate.hpp"
#include "logic/review_plan.hpp"
#include "worker/autofix_run.hpp"
#include "worker/concordia_context.hpp"
#include "worker/node_tools.hpp"
#include "worker/registered_tests.hpp"
#include "worker/review_gate_result.hpp"
#include "worker/review_runner_support.hpp"
#include "worker/review_steps.hpp"
#include "worker/review_stage_progress.hpp"
#include "worker/review_strategy.hpp"
#include "worker/reviewer.hpp"
#include "worker/support.hpp"
#include "worker/test_autofix.hpp"
#include "worker/workspace.hpp"

#include <optional>

namespace revisor::worker {

using namespace detail;

namespace {

bool contains_json(const std::vector<Json>& values, std::string_view text) {
    for (const Json& value : values)
        if (js::equals(&value, text)) return true;
    return false;
}

} // namespace

Json run_partial_verification(PartialInput input) {
    const Json& request = *input.request;
    const Json& settings = *input.settings;
    const Worktrees& worktrees = *input.worktrees;
    const Json* previous = member(&request, "previousReview");
    std::vector<Json> targets;
    auto has = [&targets](std::string_view name) { return contains_json(targets, name); };
    auto add_target = [&targets](const Json& value) {
        for (const Json& existing : targets)
            if (js::strict_equals(&existing, &value)) return;
        targets.push_back(value);
    };
    for (const Json& target : value_or(member(&request, "verificationTargets"), Json::array())) add_target(target);
    const auto execute_tests = [&](const Json& options) {
        Json merged_options = js::spread_copy(options);
        put(merged_options, "augurBlockTimeoutMs", member(&request, "augurBlockTimeoutMs"));
        return input.run_tests(merged_options);
    };
    const Json previous_reviewed_head = reviewed_head_sha_of(previous);
    const bool same_reviewed_head = is_true(member(&request, "reviewedContentUnchanged"))
                                    || (previous_reviewed_head.is_string()
                                        && js::to_lower_case(previous_reviewed_head.get<std::string>())
                                               == js::to_lower_case(js::to_string(member(&request, "headSha"))));
    const Json* reused = member(&request, "reusedStages");
    const Json reused_stages = js::is_array(reused) ? *reused : Json::array();
    Json analysis = has("anatomia") ? Json(nullptr) : previous_analysis(previous);
    if (!has("anatomia") && analysis.is_null()) plain_error("Partial verification requires the previous Anatomia result.");
    auto resolve_cli = [&]() {
        return input.anatomia_cli_path ? *input.anatomia_cli_path
                                       : resolve_anatomia_cli(opt(member(&settings, "anatomiaFolder")));
    };
    auto analyze_head = [&](const std::string& cli_path) {
        Json options = Json::object();
        options["cliPath"] = cli_path;
        options["cwd"] = worktrees.head;
        options["base"] = worktrees.merge_base;
        options["includeProjectOrphans"] = true;
        return input.analyze(options);
    };
    const Json pre_analysis = has("tests") && has("anatomia") && previous_analysis(previous).is_null()
                                  ? analyze_head(resolve_cli())
                                  : Json(nullptr);
    const Json previous_analysis_value = previous_analysis(previous);
    const Json test_target_domains =
        has("tests") ? verification_test_domains(js::nullish(&analysis) ? &pre_analysis : &analysis,
                                                 &previous_analysis_value)
                     : Json::array();
    auto verification_plan = [&](const Json& classification) {
        Json plan_input = Json::object();
        plan_input["classification"] = classification;
        put(plan_input, "testCases", member(&request, "testCases"));
        plan_input["validationMode"] = settings;
        return logic::plan_verification(plan_input);
    };
    Json plan = verification_plan(opt(member(&input.submitted, "classification")));
    auto test_options = [&](const Json& plan_value) {
        Json options = Json::object();
        options["worktreePath"] = worktrees.head;
        options["mergeBase"] = worktrees.merge_base;
        put(options, "testCases", member(&request, "testCases"));
        options["plan"] = plan_value;
        options["targetDomains"] = test_target_domains;
        put(options, "augurFolder", member(&settings, "augurFolder"));
        put(options, "anatomiaFolder", member(&settings, "anatomiaFolder"));
        options["env"] = input.env;
        return options;
    };
    Json ci = has("tests") ? execute_tests(test_options(plan)) : opt(member(previous, "ci"));
    if (!ci.is_array()) plain_error("Partial verification requires the previous test result.");
    Json reviewed_head_sha = opt(member(&request, "headSha"));
    Json reviewer = opt(member(previous, "reviewer"));
    bool autofix_applied = false;
    Json autofix_status = nullptr;
    if (has("tests") && !tests_passed(ci) && is_test_autofix_enabled(&plan) && input.run_review) {
        AutofixInput autofix_input;
        autofix_input.request = request;
        const auto forced = forced_reviewer_for(member(&settings, "forcedReviewModel"));
        autofix_input.reviewer = forced ? Json(*forced) : opt(member(previous, "reviewer"));
        autofix_input.forced_review_model = member(&settings, "forcedReviewModel");
        autofix_input.worktree_path = worktrees.head;
        autofix_input.merge_base = worktrees.merge_base;
        autofix_input.initial_ci = ci;
        autofix_input.test_options = test_options(plan);
        autofix_input.run_review = input.run_review;
        autofix_input.run_tests = execute_tests;
        autofix_input.reviewer_timeout_ms = input.reviewer_timeout_ms;
        const Json autofix = autofix_failing_tests(autofix_input);
        reviewer = opt(member(&autofix, "reviewer"));
        ci = opt(member(&autofix, "ci"));
        autofix_status = opt(member(&autofix, "status"));
        if (tests_passed(ci)) {
            const Json pre_classification = opt(member(&input.submitted, "classification"));
            input.submitted = read_change_profile(worktrees.head, worktrees.merge_base);
            autofix_applied = true;
            const Json* classification = member(&input.submitted, "classification");
            if (change_kinds_differ(ptr(pre_classification), classification)) {
                plan = verification_plan(opt(classification));
                ci = verify_autofix_plan(test_options(plan), execute_tests);
            }
            if (!input.repo_path.empty())
                reviewed_head_sha = commit_and_advance_autofix(worktrees.head, input.repo_path, request);
        }
    }
    const bool autofix_failed = has("tests") && !tests_passed(ci) && !autofix_status.is_null();
    if (has("tests")) input.steps->end(step::tests, test_counts(ci));
    const bool scans_leakage = has("leakage") || autofix_applied;
    if (scans_leakage) input.steps->begin(step::leakage);
    const Json leakage = scans_leakage
                             ? logic::scan_added_diff_for_leaks(str_or_empty(member(&input.submitted, "unifiedDiff")))
                             : opt(member(previous, "leakage"));
    if (!js::truthy(&leakage)) plain_error("Partial verification requires the previous leakage result.");
    if (scans_leakage) input.steps->end(step::leakage, leakage_counts(leakage));
    if (autofix_applied && !has("anatomia")) {
        add_target("anatomia");
        analysis = nullptr;
    }
    if (autofix_applied) add_target("security");
    if (has("tests") && tests_passed(ci)) {
        Json payload = Json::object();
        payload["ci"] = ci;
        input.checkpoint("tests", payload);
    }
    const Json* previous_anatomia = member(previous, "anatomia");
    Json baseline_function_complexity =
        value_or(member(previous_anatomia, "baselineFunctionComplexity"), Json(nullptr));
    Json baseline_complexity = nullptr;
    if (const Json* score = member(previous_anatomia, "baselineComplexityScore"); score != nullptr && score->is_number()) {
        baseline_complexity = Json::object();
        baseline_complexity["score"] = *score;
        const Json* functions = member(previous_anatomia, "baselineComplexityFunctionCount");
        if (functions != nullptr && functions->is_number()) baseline_complexity["functions"] = *functions;
    }
    if (has("anatomia")) {
        const std::string cli_path = resolve_cli();
        const Json current = js::truthy(&pre_analysis) && !autofix_applied ? pre_analysis : analyze_head(cli_path);
        Json baseline = nullptr;
        if (logic::stage_enabled(&plan, "anatomia_code_analysis")) {
            Json options = Json::object();
            options["cliPath"] = cli_path;
            options["cwd"] = worktrees.base;
            options["base"] = "HEAD";
            baseline = input.analyze(options);
        }
        analysis = current;
        const Json* quality = member(&baseline, "quality");
        baseline_complexity = value_or(member(quality, "complexity"), Json(nullptr));
        baseline_function_complexity = value_or(member(quality, "functionComplexity"), Json(nullptr));
        Json payload = Json::object();
        payload["analysis"] = analysis;
        payload["baselineComplexityScore"] = value_or(member(&baseline_complexity, "score"), Json(nullptr));
        payload["baselineComplexityFunctionCount"] = value_or(member(&baseline_complexity, "functions"), Json(nullptr));
        payload["baselineFunctionComplexity"] = baseline_function_complexity;
        payload["analysisSource"] = "anatomia-cli";
        input.checkpoint("anatomia", payload);
        input.steps->end(step::analysis, {{"violations", analysis_counts(analysis)["violations"]}});
    }
    if (!js::truthy(&analysis)) plain_error("Partial verification requires an Anatomia result.");
    const Json security = has("security")
                              ? review_security_scan(input.run_security, worktrees, leakage, ci, settings, plan)
                              : opt(member(previous, "security"));
    if (has("security")) input.steps->end(step::security, security_outcome(security));
    if (has("security") && security_stage_completed(&security)) {
        Json payload = Json::object();
        payload["security"] = security;
        input.checkpoint("security", payload);
    }
    Json actually_reused = Json::array();
    for (const Json& stage : reused_stages) {
        bool targeted = false;
        for (const Json& target : targets)
            if (js::strict_equals(&target, &stage)) targeted = true;
        if (!targeted) actually_reused.push_back(stage);
    }
    std::string target_list;
    for (std::size_t i = 0; i < targets.size(); ++i) {
        if (i > 0) target_list += ",";
        if (!js::nullish(&targets[i])) target_list += js::to_string(&targets[i]);
    }
    const Json* classification = member(&input.submitted, "classification");
    const Json review_word = "review";
    const bool intent_completed = js::includes(actually_reused, &review_word) || is_true(member(previous, "intentReviewCompleted"));
    Json gate_input = Json::object();
    gate_input["request"] = request;
    gate_input["firstAnalysis"] = nullptr;
    gate_input["finalAnalysis"] = analysis;
    if (js::truthy(&baseline_complexity)) {
        Json quality = Json::object();
        quality["complexity"] = baseline_complexity;
        quality["functionComplexity"] = baseline_function_complexity;
        gate_input["baseline"] = Json::object({{"quality", quality}});
    } else {
        gate_input["baseline"] = nullptr;
    }
    if (!reviewer.is_discarded()) gate_input["reviewer"] = reviewer;
    gate_input["unifiedDiff"] = value_or(member(&input.submitted, "unifiedDiff"), Json(nullptr));
    gate_input["changedPaths"] = value_or(member(&input.submitted, "changedPaths"), Json::array());
    gate_input["contextSource"] = (autofix_applied ? "partial-verification-after-test-autofix:" : "partial-verification:")
                                  + target_list;
    if (!reviewed_head_sha.is_discarded()) gate_input["reviewedHeadSha"] = reviewed_head_sha;
    gate_input["complexityDropThreshold"] = input.complexity_drop_threshold;
    gate_input["initialLeakage"] = leakage;
    gate_input["leakage"] = leakage;
    gate_input["ci"] = ci;
    put(gate_input, "docsOnly", member(classification, "docsOnly"));
    put(gate_input, "docsOrConfigOnly", member(classification, "docsOrConfigOnly"));
    gate_input["plan"] = plan;
    put(gate_input, "classification", classification);
    if (!security.is_discarded()) gate_input["security"] = security;
    gate_input["intentReviewCompleted"] = intent_completed;
    gate_input["antipatterns"] = value_or(member(previous, "antipatterns"), Json(nullptr));
    Json result = build_gate_result(gate_input, input.env);
    const Json runtime_verification =
        same_reviewed_head && !autofix_applied
            ? value_or(member(previous, "runtimeVerification"), result["runtimeVerification"])
            : result["runtimeVerification"];
    Json risk_input = Json::object();
    put(risk_input, "classification", classification);
    risk_input["reasons"] = result["reasons"];
    risk_input["advisories"] = result["advisories"];
    risk_input["analysis"] = analysis;
    put(risk_input, "complexityScoreDelta", member(&result, "complexityScoreDelta"));
    risk_input["leakage"] = leakage;
    risk_input["ci"] = ci;
    risk_input["runtimeVerification"] = runtime_verification;
    risk_input["plan"] = plan;
    put(risk_input, "docsOnly", member(classification, "docsOnly"));
    result["runtimeVerification"] = runtime_verification;
    result["mergeRisk"] = logic::assess_merge_risk(risk_input);
    result["reusedStages"] = actually_reused;
    result["reviewerOutput"] = intent_completed ? value_or(member(previous, "reviewerOutput"), Json(nullptr)) : Json(nullptr);
    if (autofix_failed) {
        result["humanQuestion"] = test_autofix_human_question(ptr(autofix_status));
    } else {
        const Json domain_review = logic::stage_enabled(&plan, "anatomia_domain_review");
        result["humanQuestion"] =
            logic::needs_target_domain(&analysis, member(classification, "docsOrConfigOnly"),
                                       member(classification, "codeDomainRequired"), &domain_review)
                ? Json(target_domain_question(member(&request, "repository"), member(&request, "number")))
                : Json(nullptr);
    }
    return result;
}

} // namespace revisor::worker
