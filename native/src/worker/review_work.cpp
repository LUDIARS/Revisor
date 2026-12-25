// Domain: review-plan
#include "worker/review_work.hpp"

#include "common/js_json.hpp"
#include "common/js_ops.hpp"
#include "common/js_value.hpp"
#include "worker/registered_checks.hpp"
#include "worker/review_tools.hpp"
#include "worker/support.hpp"

namespace revisor::worker {

using namespace detail;

Json analyze_pr_from_options(const Json& options) {
    AnalyzePrOptions run;
    run.cli_path = str_or_empty(member(&options, "cliPath"));
    run.cwd = str_or_empty(member(&options, "cwd"));
    run.base = str_or_empty(member(&options, "base"));
    run.enforce_dual_layer_domain_gate = js::truthy(member(&options, "enforceDualLayerDomainGate"));
    run.include_project_orphans = js::truthy(member(&options, "includeProjectOrphans"));
    return analyze_pr(run);
}

Json run_planned_tests_from_options(const Json& options, const std::function<void(const Json&)>& on_check_started,
                                    const std::function<void(const Json&)>& on_check_result) {
    CheckOptions run;
    run.worktree_path = str_or_empty(member(&options, "worktreePath"));
    run.merge_base = str_or_empty(member(&options, "mergeBase"));
    if (const Json* folder = member(&options, "anatomiaFolder")) run.anatomia_folder = *folder;
    run.augur_folder = str_or_empty(member(&options, "augurFolder"));
    if (const Json* timeout = member(&options, "augurBlockTimeoutMs"); timeout != nullptr && timeout->is_number())
        run.augur_block_timeout_ms = timeout->get<long long>();
    if (const Json* cases = member(&options, "testCases")) run.test_cases = *cases;
    if (const Json* plan = member(&options, "plan")) run.plan = *plan;
    if (const Json* domains = member(&options, "targetDomains")) run.target_domains = *domains;
    if (const Json* head = member(&options, "headSha"); is_string(head)) run.head_sha = head->get<std::string>();
    if (const Json* env = member(&options, "env"); env != nullptr && env->is_object()) {
        EnvList list;
        for (const auto& [name, value] : env->items())
            if (value.is_string()) list.emplace_back(name, value.get<std::string>());
        run.env = list;
    }
    run.on_check_started = on_check_started;
    run.on_check_result = on_check_result;
    return run_secure_planned_tests(run);
}

Json run_reviewer_from_options(const Json& options) {
    ReviewerRun run;
    const Json* reviewer = member(&options, "reviewer");
    run.reviewer = reviewer == nullptr ? Json(nullptr) : *reviewer;
    run.cwd = str_or_empty(member(&options, "cwd"));
    run.prompt = str_or_empty(member(&options, "prompt"));
    if (const Json* timeout = member(&options, "timeoutMs"); timeout != nullptr && timeout->is_number())
        run.timeout_ms = timeout->get<long long>();
    run.read_only = js::truthy(member(&options, "readOnly"));
    if (const Json* purpose = member(&options, "purpose"); is_string(purpose)) run.purpose = purpose->get<std::string>();
    if (const Json* effort = member(&options, "effort"); is_string(effort)) run.effort = effort->get<std::string>();
    if (const Json* forced = member(&options, "forcedModel")) run.forced_model = *forced;
    if (const Json* forced_effort = member(&options, "forcedEffort"); is_string(forced_effort))
        run.forced_effort = forced_effort->get<std::string>();
    return run_reviewer(run);
}

Json run_security_scan_from_options(const Json& options) {
    const Json* timeout = member(&options, "timeoutMs");
    const Json* settings = member(&options, "settings");
    return run_security_scan(str_or_empty(member(&options, "worktreePath")), str_or_empty(member(&options, "diffBase")),
                             settings == nullptr ? Json::object() : *settings,
                             timeout != nullptr && timeout->is_number() ? timeout->get<long long>() : 30LL * 60'000);
}

StageOperations default_stage_operations() {
    StageOperations operations;
    operations.analyze = analyze_pr_from_options;
    operations.initial_analyze = [](const Json& options) {
        return ensure_initial_analysis(str_or_empty(member(&options, "cliPath")), str_or_empty(member(&options, "repoPath")),
                                       str_or_empty(member(&options, "repository")));
    };
    operations.run_tests = run_planned_tests_from_options;
    operations.review = run_reviewer_from_options;
    operations.security = run_security_scan_from_options;
    return operations;
}

Json run_review_work(const Json& work, const StageOperations& operations, const std::function<std::string()>& forced_model,
                     const std::function<std::string()>& forced_effort, const ProgressCall& on_progress) {
    if (!is_object_like(&work)) js::throw_type_error("Review work must be an object.");
    const Json* options = member(&work, "options");
    if (!is_object_like(options)) js::throw_type_error("Review work options must be an object.");
    Json start = Json::object();
    start["type"] = "stage-start";
    on_progress(start);
    const Json* stage = member(&work, "stage");
    if (js::equals(stage, review_work_stage::analyze)) return operations.analyze(*options);
    if (js::equals(stage, review_work_stage::initial_analyze)) return operations.initial_analyze(*options);
    if (js::equals(stage, review_work_stage::test)) {
        return operations.run_tests(
            *options,
            [&on_progress](const Json& check) {
                Json event = Json::object();
                event["type"] = "ci-start";
                event["check"] = check;
                on_progress(event);
            },
            [&on_progress](const Json& check) {
                Json event = Json::object();
                event["type"] = "ci-result";
                event["check"] = check;
                on_progress(event);
            });
    }
    if (js::equals(stage, review_work_stage::review)) {
        Json merged = Json::object();
        merged["forcedModel"] = forced_model();
        merged["forcedEffort"] = forced_effort();
        js::spread_into(merged, *options);
        if (js::equals(member(options, "purpose"), "auxiliary")) {
            merged["forcedModel"] = "";
            merged["forcedEffort"] = "";
        }
        return operations.review(merged);
    }
    if (js::equals(stage, review_work_stage::security)) return operations.security(*options);
    plain_error("Unsupported review work stage '" + js::to_string(stage) + "'.");
}

} // namespace revisor::worker
