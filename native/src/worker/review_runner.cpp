// Domain: review-plan
#include "worker/review_runner.hpp"

#include "cli/catalog.hpp"
#include "cli/config_store.hpp"
#include "common/js_date.hpp"
#include "common/js_json.hpp"
#include "common/js_ops.hpp"
#include "logic/leakage.hpp"
#include "logic/review_gate.hpp"
#include "logic/review_plan.hpp"
#include "worker/anatomia_review.hpp"
#include "worker/autofix_run.hpp"
#include "worker/node_tools.hpp"
#include "worker/partial_verification.hpp"
#include "worker/registered_tests.hpp"
#include "worker/review_fallback.hpp"
#include "worker/review_gate_result.hpp"
#include "worker/review_prompt.hpp"
#include "worker/review_report.hpp"
#include "worker/review_runner_support.hpp"
#include "worker/review_steps.hpp"
#include "worker/reviewer.hpp"
#include "worker/security_scan.hpp"
#include "worker/support.hpp"
#include "worker/workspace.hpp"

#include <future>
#include <iostream>
#include <optional>

namespace revisor::worker {

using namespace detail;

namespace {

Json env_json(const cli::Env& env) {
    Json out = Json::object();
    for (const auto& [name, value] : env.list()) out[name] = value;
    return out;
}

/** reportStageCompleted(report, checkpoint): a failure is written to stderr, never thrown. */
void report_stage_completed(const RecordCall& report, const Json& checkpoint) {
    if (!report) return;
    try {
        report(checkpoint);
    } catch (const std::exception& error) {
        std::cerr << "Revisor could not record the '" << js::to_string(member(&checkpoint, "stage"))
                  << "' review-stage checkpoint for " << js::to_string(member(&checkpoint, "localPrId")) << ": "
                  << error.what() << "\n";
    }
}

} // namespace

// ---- defaults ----

RunnerDeps default_runner_deps(const std::string& cwd) {
    RunnerDeps deps;
    deps.cwd = cwd;
    deps.env = cli::Env::current();
    const StageOperations operations = default_stage_operations();
    deps.run_review = operations.review;
    deps.run_security = operations.security;
    deps.run_tests = operations.run_tests;
    deps.analyze = operations.analyze;
    deps.initial_analyze = operations.initial_analyze;
    deps.mutate_worktrees = with_worktree_mutation_lock;
    deps.transport = default_http_transport();
    deps.fetch_antipatterns = [](const std::string& root) {
        ElegantiaFetch options;
        options.cwd = root;
        return fetch_elegantia_antipatterns(options);
    };
    return deps;
}

void run_side_by_side(const std::function<void()>& first, const std::function<void()>& second) {
    // The future waits in its destructor, so an error of `first` leaves only after `second` ended.
    std::future<void> other = std::async(std::launch::async, second);
    first();
    other.get();
}

// ---- createPrReviewRunner ----

Json run_pr_review(const RunnerDeps& deps, const Json& request) {
    if (!js::strict_equals(member(&request, "repository"), member(&request, "headRepository")))
        plain_error("Fork pull requests are not eligible for the local autofix review");
    const Json configured = cli::config::read_settings(deps.env);
    Json settings = configured;
    if (is_true(member(&request, "riskReassessment"))) {
        settings = js::spread_copy(configured);
        settings["costValidationModeEnabled"] = false;
        settings["costValidationSkipReview"] = false;
        settings["costValidationSkipGenius"] = false;
        settings["costValidationSkipAnatomiaDomain"] = false;
    }
    const Json env = env_json(deps.env);
    const std::string workspace_root = cli::catalog::find_workspace_root(deps.cwd);
    const std::string repo_path = str_or_empty(member(&request, "rootPath"));
    const auto report_stage = [&](const std::string& stage, const Json& payload) {
        Json checkpoint = Json::object();
        put(checkpoint, "localPrId", member(&request, "localPrId"));
        put(checkpoint, "jobId", member(&request, "jobId"));
        checkpoint["stage"] = stage;
        put(checkpoint, "headSha", member(&request, "headSha"));
        js::spread_into(checkpoint, payload);
        report_stage_completed(deps.on_review_stage_completed, checkpoint);
    };
    bool worktree_matches_head = true;
    const Checkpoint checkpoint = [&](const std::string& stage, const Json& payload) {
        if (worktree_matches_head) report_stage(stage, payload);
    };
    const StepReport steps(deps.on_review_step, request);
    Worktrees worktrees;
    deps.mutate_worktrees(repo_path, [&] { worktrees = prepare_local_worktrees(request, settings); });
    auto cleanup = [&] {
        deps.mutate_worktrees(repo_path, [&] { cleanup_worktrees(repo_path, worktrees); });
    };
    Json result;
    const auto body = [&]() -> Json {
        Json result;
        const auto run_stage = [&](const char* stage, const Json& options, int priority) -> Json {
            const std::string stage_name = stage;
            const std::string report_name = stage_name == review_work_stage::initial_analyze ? "anatomia"
                                            : stage_name == review_work_stage::test           ? "tests"
                                            : stage_name == review_work_stage::review         ? "review"
                                                                                              : stage_name;
            const ProgressCall on_progress = [&, report_name](const Json& event) {
                const Json* type = member(&event, "type");
                const RecordCall* report = js::equals(type, "stage-start")  ? &deps.on_review_stage_started
                                           : js::equals(type, "ci-start")  ? &deps.on_review_ci_started
                                           : js::equals(type, "ci-result") ? &deps.on_review_ci_result
                                                                           : nullptr;
                if (report == nullptr || !*report) return;
                Json record = Json::object();
                put(record, "localPrId", member(&request, "localPrId"));
                put(record, "jobId", member(&request, "jobId"));
                put(record, "headSha", member(&request, "headSha"));
                record["stage"] = report_name;
                put(record, "check", member(&event, "check"));
                record["at"] = value_or(member(&event, "at"), Json(js::iso_now()));
                report_stage_completed(*report, record);
            };
            if (!deps.schedule_work) {
                Json start = Json::object();
                start["type"] = "stage-start";
                on_progress(start);
                if (stage_name == review_work_stage::review) return deps.run_review(options);
                if (stage_name == review_work_stage::test) {
                    return deps.run_tests(
                        options,
                        [&](const Json& check) {
                            Json event = Json::object();
                            event["type"] = "ci-start";
                            event["check"] = check;
                            on_progress(event);
                        },
                        [&](const Json& check) {
                            Json event = Json::object();
                            event["type"] = "ci-result";
                            event["check"] = check;
                            on_progress(event);
                        });
                }
                if (stage_name == review_work_stage::analyze) return deps.analyze(options);
                if (stage_name == review_work_stage::initial_analyze) return deps.initial_analyze(options);
                if (stage_name == review_work_stage::security) return deps.run_security(options);
                plain_error("Unsupported review stage '" + stage_name + "'.");
            }
            Json work = Json::object();
            work["stage"] = stage_name;
            put(work, "repository", member(&request, "repository"));
            put(work, "number", member(&request, "number"));
            put(work, "localPrId", member(&request, "localPrId"));
            work["options"] = options;
            Json schedule_options = Json::object();
            schedule_options["priority"] = priority;
            put(schedule_options, "reviewLane", member(&request, "reviewLane"));
            return deps.schedule_work(work, schedule_options, on_progress);
        };
        const ReviewCall execute_review = [&](const Json& options) {
            return run_stage(review_work_stage::review, options, 0);
        };
        const std::function<Json(const Json&)> run_test_stage = [&](const Json& options) {
            steps.begin(step::tests);
            return run_stage(review_work_stage::test, options, 1);
        };
        const std::function<Json(const Json&)> execute_tests = [&](const Json& options) {
            Json merged_options = js::spread_copy(options);
            put(merged_options, "augurBlockTimeoutMs", member(&request, "augurBlockTimeoutMs"));
            return run_test_stage(merged_options);
        };
        const bool enforce_dual_layer = js::equals(member(&settings, "anatomiaDualLayerGateMode"), "enforced");
        const std::function<Json(const Json&)> execute_analysis = [&](const Json& options) {
            Json merged_options = js::spread_copy(options);
            merged_options["enforceDualLayerDomainGate"] = enforce_dual_layer;
            const bool of_base = js::equals(member(&options, "base"), "HEAD");
            merged_options["includeProjectOrphans"] = !of_base;
            const char* const part = of_base ? step::analysis_baseline : step::analysis_head;
            steps.begin(part);
            Json analysis = run_stage(review_work_stage::analyze, merged_options, 1);
            steps.end(part, analysis_counts(analysis));
            return analysis;
        };
        const std::function<Json(const Json&)> execute_initial_analysis = [&](const Json& options) {
            return run_stage(review_work_stage::initial_analyze, options, 1);
        };
        const std::function<Json(const Json&)> execute_security = [&](const Json& options) {
            steps.begin(step::security);
            return run_stage(review_work_stage::security, options, 2);
        };
        const Json* forced_review_model = member(&settings, "forcedReviewModel");
        const auto review_with_fallback = [&](const Json& options) {
            return run_review_with_capacity_fallback(options, execute_review, forced_review_model);
        };

        Json submitted = read_change_profile(worktrees.head, worktrees.merge_base);
        auto classification_of = [](const Json& profile) {
            return opt(member(&profile, "classification"));
        };
        Json docs_only = opt(member(member(&submitted, "classification"), "docsOnly"));
        Json docs_or_config_only =
            opt(member(member(&submitted, "classification"), "docsOrConfigOnly"));
        assert_meaningful_review_diff(&submitted);
        const bool partial_review = js::equals(member(&request, "reviewMode"), "verification");
        steps.end(step::workspace, {{"headSha", str_or_empty(member(&request, "headSha"))},
                                    {"changedFiles", size_of(member(&submitted, "changedPaths"))},
                                    {"scope", partial_review ? "verification" : "full"}});
        steps.begin(step::checks);
        if (partial_review) {
            const Json* targets = member(&request, "verificationTargets");
            const Json anatomia_word = "anatomia";
            std::optional<std::string> partial_cli;
            if (targets != nullptr && targets->is_array() && js::includes(*targets, &anatomia_word))
                partial_cli = resolve_anatomia_cli(opt(member(&settings, "anatomiaFolder")));
            PartialInput partial;
            partial.request = &request;
            partial.submitted = submitted;
            partial.settings = &settings;
            partial.worktrees = &worktrees;
            partial.anatomia_cli_path = partial_cli;
            partial.env = env;
            partial.run_security = execute_security;
            partial.complexity_drop_threshold = deps.complexity_drop_threshold;
            partial.analyze = execute_analysis;
            partial.run_tests = run_test_stage;
            partial.checkpoint = checkpoint;
            partial.run_review = execute_review;
            partial.reviewer_timeout_ms = deps.reviewer_timeout_ms;
            partial.repo_path = repo_path;
            partial.steps = &steps;
            result = run_partial_verification(std::move(partial));
            return result;
        }
        steps.begin(step::leakage);
        Json initial_leakage = logic::scan_added_diff_for_leaks(str_or_empty(member(&submitted, "unifiedDiff")));
        steps.end(step::leakage, leakage_counts(initial_leakage));
        const Json* test_cases = member(&request, "testCases");
        const Json deterministic_plan = logic::plan_review(classification_of(submitted), test_cases);
        const Json front_gate_plan = logic::apply_cost_validation_mode(deterministic_plan, &settings);
        const Json anatomia_folder = opt(member(&settings, "anatomiaFolder"));
        const Json submitted_classification = classification_of(submitted);
        Json anatomia_gate = run_anatomia_review_gate(
            member(&settings, "anatomiaReviewGateEnabled"),
            [](const Json& folder) { return resolve_anatomia_cli(folder); },
            [&](const std::string& cli_path, const std::string& cwd, const std::string& base) {
                Json options = Json::object();
                options["cliPath"] = cli_path;
                options["cwd"] = cwd;
                options["base"] = base;
                return execute_analysis(options);
            },
            anatomia_folder, worktrees.head, worktrees.merge_base, &front_gate_plan, ptr(submitted_classification));
        auto blocked_input = [&](const Json& gate, const Json& leakage_value, const Json& plan_value) {
            Json input = Json::object();
            input["request"] = request;
            input["gate"] = gate;
            input["complexityDropThreshold"] = deps.complexity_drop_threshold;
            input["initialLeakage"] = leakage_value;
            if (!docs_only.is_discarded()) input["docsOnly"] = docs_only;
            if (!docs_or_config_only.is_discarded()) input["docsOrConfigOnly"] = docs_or_config_only;
            put(input, "unifiedDiff", member(&submitted, "unifiedDiff"));
            put(input, "changedPaths", member(&submitted, "changedPaths"));
            input["plan"] = plan_value;
            const Json classification = classification_of(submitted);
            if (!classification.is_discarded()) input["classification"] = classification;
            return input;
        };
        const auto end_analysis = [&](const Json& analysis) {
            Json outcome = {{"violations", analysis_counts(analysis)["violations"]}};
            if (const Json* status = member(&anatomia_gate, "status"); is_string(status)) outcome["gate"] = *status;
            steps.end(step::analysis, outcome);
        };
        if (js::equals(member(&anatomia_gate, "status"), "blocked")) {
            end_analysis(opt(member(&anatomia_gate, "analysis")));
            result = build_anatomia_blocked_result(blocked_input(anatomia_gate, initial_leakage, front_gate_plan), env);
            return result;
        }
        {
            Json narrative_input = Json::object();
            narrative_input["request"] = request;
            put(narrative_input, "diffText", member(&submitted, "unifiedDiff"));
            narrative_input["leakage"] = initial_leakage;
            put(narrative_input, "reviewer", member(&settings, "fallbackReviewer"));
            narrative_input["cwd"] = worktrees.head;
            narrative_input["mergeBase"] = worktrees.merge_base;
            narrative_input["enabled"] = !is_true(member(&settings, "costValidationSkipReview"));
            bool present = false;
            const std::function<void(const Json&)> on_reconciled = [&](const Json& narrative) {
                present = true;
                deps.on_narrative_reconciled(narrative);
            };
            steps.begin(step::narrative);
            reconcile_narrative_for_review(narrative_input, execute_review,
                                           deps.on_narrative_reconciled ? &on_reconciled : nullptr,
                                           default_commit_subjects_loader());
            steps.end(step::narrative, {{"present", present}});
        }
        const auto concordia_url = optional_concordia_url(deps.cwd, member(&settings, "concordiaContextEnabled"));
        const Json author_context = load_concordia_context(concordia_url, member(&request, "repository"),
                                                           member(&request, "headRef"), deps.transport);
        const auto forced = forced_reviewer_for(forced_review_model);
        Json external_reviewer =
            forced ? Json(*forced)
                   : Json(reviewer_for_provider(member(&author_context, "provider"),
                                                str_or_empty(member(&settings, "fallbackReviewer")),
                                                is_true(member(&settings, "oppositeModelReviewEnabled"))));
        Json advice_input = Json::object();
        if (js::truthy(member(&settings, "costValidationSkipReview"))) advice_input["advisor"] = "none";
        else put(advice_input, "advisor", member(&settings, "planAdvisor"));
        advice_input["plan"] = deterministic_plan;
        advice_input["request"] = request;
        put(advice_input, "testCases", test_cases);
        advice_input["cwd"] = worktrees.head;
        put(advice_input, "augurFolder", member(&settings, "augurFolder"));
        put(advice_input, "anatomiaFolder", member(&settings, "anatomiaFolder"));
        advice_input["reviewer"] = external_reviewer;
        advice_input["leakageClear"] = findings_of(initial_leakage) == 0;
        Json plan = advise_plan(advice_input, execute_review, default_process_call());
        plan = logic::apply_cost_validation_mode(plan, &settings);
        Json code_domain_required =
            js::truthy(member(&submitted_classification, "codeDomainRequired"))
                ? Json(logic::stage_enabled(&plan, "anatomia_domain_review"))
                : opt(member(&submitted_classification, "codeDomainRequired"));
        const bool code_analysis = logic::stage_enabled(&plan, "anatomia_code_analysis");
        const bool anatomia_unavailable = is_true(member(&anatomia_gate, "unavailable"));
        Json anatomia_cli_path = nullptr;
        if (!anatomia_unavailable) {
            const Json* gate_cli = member(&anatomia_gate, "cliPath");
            anatomia_cli_path = !js::nullish(gate_cli) ? *gate_cli : Json(resolve_anatomia_cli(anatomia_folder));
        }
        auto analyze_head = [&]() {
            Json options = Json::object();
            options["cliPath"] = anatomia_cli_path;
            options["cwd"] = worktrees.head;
            options["base"] = worktrees.merge_base;
            return execute_analysis(options);
        };
        Json initial = js::truthy(member(&anatomia_gate, "analysis")) ? anatomia_gate["analysis"] : analyze_head();
        Json first_analysis = nullptr;
        Json baseline = nullptr;
        if (!anatomia_unavailable && code_analysis) {
            Json initial_options = Json::object();
            initial_options["cliPath"] = anatomia_cli_path;
            initial_options["repoPath"] = repo_path;
            put(initial_options, "repository", member(&request, "repository"));
            Json base_options = Json::object();
            base_options["cliPath"] = anatomia_cli_path;
            base_options["cwd"] = worktrees.base;
            base_options["base"] = "HEAD";
            // The project-wide analysis and the base one do not depend on each other.
            const auto run_both = deps.run_both ? deps.run_both : run_side_by_side;
            run_both([&] { first_analysis = execute_initial_analysis(initial_options); },
                     [&] { baseline = execute_analysis(base_options); });
        }
        if (!anatomia_unavailable) {
            const Json* complexity = member(member(&baseline, "quality"), "complexity");
            Json payload = Json::object();
            payload["analysis"] = initial;
            if (js::truthy(&baseline)) put(payload, "baselineComplexityScore", member(complexity, "score"));
            else payload["baselineComplexityScore"] = nullptr;
            payload["baselineComplexityFunctionCount"] = value_or(member(complexity, "functions"), Json(nullptr));
            payload["baselineFunctionComplexity"] =
                value_or(member(member(&baseline, "quality"), "functionComplexity"), Json(nullptr));
            payload["analysisSource"] = "anatomia-cli";
            checkpoint("anatomia", payload);
        }
        end_analysis(initial);
        auto strategy_for = [&](const Json& classification, const Json& diff, const Json& analysis) {
            return select_review_strategy(ptr(classification), ptr(diff), ptr(analysis), &settings);
        };
        Json review_strategy =
            strategy_for(submitted_classification, opt(member(&submitted, "unifiedDiff")), initial);
        plan["reviewStrategy"] = review_strategy;
        auto target_domains_of = [](const Json& analysis) {
            return opt(member(member(&analysis, "domain"), "targetDomains"));
        };
        auto test_options = [&](const Json& plan_value, bool with_head) {
            Json options = Json::object();
            options["worktreePath"] = worktrees.head;
            options["mergeBase"] = worktrees.merge_base;
            put(options, "testCases", test_cases);
            options["plan"] = plan_value;
            const Json domains = target_domains_of(initial);
            if (!domains.is_discarded()) options["targetDomains"] = domains;
            if (with_head) put(options, "headSha", member(&request, "headSha"));
            put(options, "augurFolder", member(&settings, "augurFolder"));
            put(options, "anatomiaFolder", member(&settings, "anatomiaFolder"));
            options["env"] = env;
            return options;
        };
        Json initial_ci = execute_tests(test_options(plan, true));
        if (tests_passed(initial_ci)) {
            checkpoint("tests", Json::object({{"ci", initial_ci}}));
            steps.end(step::tests, test_counts(initial_ci));
        }
        const auto scan_security = [&] {
            Json security = review_security_scan(execute_security, worktrees, initial_leakage, initial_ci, settings, plan);
            steps.end(step::security, security_outcome(security));
            return security;
        };
        Json initial_security = scan_security();
        if (security_stage_completed(&initial_security))
            checkpoint("security", Json::object({{"security", initial_security}}));
        Json gate_input = Json::object();
        gate_input["request"] = request;
        gate_input["firstAnalysis"] = first_analysis;
        gate_input["baseline"] = baseline;
        gate_input["complexityDropThreshold"] = deps.complexity_drop_threshold;
        gate_input["initialLeakage"] = initial_leakage;
        put(gate_input, "unifiedDiff", member(&submitted, "unifiedDiff"));
        put(gate_input, "changedPaths", member(&submitted, "changedPaths"));
        gate_input["plan"] = plan;
        if (!submitted_classification.is_discarded()) gate_input["classification"] = submitted_classification;
        gate_input["security"] = initial_security;
        gate_input["anatomiaGate"] = anatomia_gate;
        gate_input["analysisSource"] = anatomia_unavailable ? "anatomia-unavailable" : "anatomia-cli";
        const auto docs_fields = [&](Json& input) {
            if (docs_only.is_discarded()) input.erase("docsOnly");
            else input["docsOnly"] = docs_only;
            if (docs_or_config_only.is_discarded()) input.erase("docsOrConfigOnly");
            else input["docsOrConfigOnly"] = docs_or_config_only;
        };
        const Json context_source_or = [&](const char* fallback) {
            return value_or(member(&author_context, "source"), Json(fallback));
        }("leakage-blocked");
        if (findings_of(initial_leakage) > 0) {
            Json input = js::spread_copy(gate_input);
            input["finalAnalysis"] = initial;
            input["reviewer"] = nullptr;
            input["contextSource"] = context_source_or;
            put(input, "reviewedHeadSha", member(&request, "headSha"));
            input["leakage"] = initial_leakage;
            input["ci"] = initial_ci;
            docs_fields(input);
            input["security"] = initial_security;
            result = build_gate_result(input, env);
            result["humanQuestion"] = "自動レビューを開始する前に情報流出候補を解消してください";
            return result;
        }
        if (!tests_passed(initial_ci)) {
            if (!is_test_autofix_enabled(&plan)) {
                steps.end(step::tests, test_counts(initial_ci));
                Json input = js::spread_copy(gate_input);
                input["finalAnalysis"] = initial;
                input["reviewer"] = "skipped";
                input["contextSource"] = "cost-validation-mode";
                put(input, "reviewedHeadSha", member(&request, "headSha"));
                input["leakage"] = initial_leakage;
                input["ci"] = initial_ci;
                docs_fields(input);
                input["security"] = initial_security;
                input["intentReviewCompleted"] = true;
                result = build_gate_result(input, env);
                result["humanQuestion"] = "検証を続行する前に登録テストを成功させてください";
                return result;
            }
            worktree_matches_head = false;
            AutofixInput autofix_input;
            autofix_input.request = request;
            autofix_input.reviewer = external_reviewer;
            autofix_input.forced_review_model = forced_review_model;
            autofix_input.worktree_path = worktrees.head;
            autofix_input.merge_base = worktrees.merge_base;
            autofix_input.initial_ci = initial_ci;
            autofix_input.test_options = test_options(plan, false);
            autofix_input.run_review = execute_review;
            autofix_input.run_tests = execute_tests;
            autofix_input.reviewer_timeout_ms = deps.reviewer_timeout_ms;
            const Json autofix = autofix_failing_tests(autofix_input);
            external_reviewer = opt(member(&autofix, "reviewer"));
            initial_ci = opt(member(&autofix, "ci"));
            if (!tests_passed(initial_ci)) {
                steps.end(step::tests, test_counts(initial_ci));
                Json input = js::spread_copy(gate_input);
                input["finalAnalysis"] = initial;
                if (!external_reviewer.is_discarded()) input["reviewer"] = external_reviewer;
                input["contextSource"] = "registered-test-autofix";
                put(input, "reviewedHeadSha", member(&request, "headSha"));
                input["leakage"] = initial_leakage;
                input["ci"] = initial_ci;
                docs_fields(input);
                input["security"] = initial_security;
                result = build_gate_result(input, env);
                result["humanQuestion"] = test_autofix_human_question(member(&autofix, "status"));
                return result;
            }
            const Json pre_classification = classification_of(submitted);
            submitted = read_change_profile(worktrees.head, worktrees.merge_base);
            const Json classification = classification_of(submitted);
            docs_only = opt(member(&classification, "docsOnly"));
            docs_or_config_only = opt(member(&classification, "docsOrConfigOnly"));
            if (change_kinds_differ(ptr(pre_classification), ptr(classification))) {
                plan = logic::apply_cost_validation_mode(logic::plan_review(classification, test_cases), &settings);
                initial_ci = verify_autofix_plan(test_options(plan, false), execute_tests);
            }
            steps.end(step::tests, test_counts(initial_ci));
            code_domain_required = js::truthy(member(&classification, "codeDomainRequired"))
                                       ? Json(logic::stage_enabled(&plan, "anatomia_domain_review"))
                                       : opt(member(&classification, "codeDomainRequired"));
            initial_leakage = logic::scan_added_diff_for_leaks(str_or_empty(member(&submitted, "unifiedDiff")));
            if (!anatomia_unavailable) {
                initial = analyze_head();
                if (js::truthy(member(&settings, "anatomiaReviewGateEnabled"))) {
                    anatomia_gate = evaluate_anatomia_review_gate(initial, &anatomia_cli_path, &plan, ptr(classification));
                    if (js::equals(member(&anatomia_gate, "status"), "blocked")) {
                        Json input = blocked_input(anatomia_gate, initial_leakage, plan);
                        input["leakage"] = initial_leakage;
                        input["ci"] = initial_ci;
                        if (!external_reviewer.is_discarded()) input["reviewer"] = external_reviewer;
                        input["contextSource"] = "anatomia-review-gate-after-test-autofix";
                        result = build_anatomia_blocked_result(input, env);
                        return result;
                    }
                }
            }
            review_strategy =
                strategy_for(classification, opt(member(&submitted, "unifiedDiff")), initial);
            plan["reviewStrategy"] = review_strategy;
            initial_security = scan_security();
            gate_input["initialLeakage"] = initial_leakage;
            gate_input["plan"] = plan;
            if (classification.is_discarded()) gate_input.erase("classification");
            else gate_input["classification"] = classification;
            gate_input["security"] = initial_security;
            gate_input["anatomiaGate"] = anatomia_gate;
        }
        if (!logic::stage_enabled(&plan, "reviewer_autofix")) {
            const Json reviewed = read_change_profile(worktrees.head, worktrees.merge_base);
            const Json final_leakage = logic::scan_added_diff_for_leaks(str_or_empty(member(&reviewed, "unifiedDiff")));
            if (findings_of(final_leakage) > 0)
                plain_error("Test autofix introduced potential information leakage; changes were discarded before "
                            "commit or push.");
            const std::string reviewed_head = commit_and_advance_autofix(worktrees.head, repo_path, request);
            Json input = js::spread_copy(gate_input);
            input["finalAnalysis"] = initial;
            input["reviewer"] = "skipped";
            input["contextSource"] = "cost-validation-mode";
            input["reviewedHeadSha"] = reviewed_head;
            put(input, "unifiedDiff", member(&reviewed, "unifiedDiff"));
            put(input, "changedPaths", member(&reviewed, "changedPaths"));
            input["leakage"] = final_leakage;
            input["ci"] = initial_ci;
            docs_fields(input);
            input["plan"] = plan;
            put(input, "classification", member(&reviewed, "classification"));
            input["security"] = initial_security;
            input["intentReviewCompleted"] = true;
            result = build_gate_result(input, env);
            result["humanQuestion"] = nullptr;
            return result;
        }
        logic::review_tier(&plan);
        steps.begin(step::reviewer);
        Json reviewer = external_reviewer;
        Json investigation = nullptr;
        if (js::equals(member(&review_strategy, "mode"), "multi-agent")) {
            Json options = Json::object();
            if (!reviewer.is_discarded()) options["reviewer"] = reviewer;
            options["cwd"] = worktrees.head;
            options["prompt"] = investigation_prompt(&request, &initial, member(&submitted, "unifiedDiff"));
            options["timeoutMs"] = deps.reviewer_timeout_ms;
            options["readOnly"] = true;
            if (const Json* investigator = member(&review_strategy, "investigator"); investigator != nullptr)
                js::spread_into(options, *investigator);
            investigation = review_with_fallback(options);
            reviewer = opt(member(&investigation, "reviewer"));
            if (!js::truthy(member(&investigation, "ok"))) {
                const Json stage = "investigation";
                plain_error(reviewer_failure_error(&stage, &investigation));
            }
        }
        const Json antipattern_perspective = deps.fetch_antipatterns(workspace_root);
        Json prompt_input = Json::object();
        prompt_input["request"] = request;
        prompt_input["analysis"] = initial;
        prompt_input["authorContext"] = author_context;
        prompt_input["unifiedDiff"] = js::slice_units(js::to_string(member(&submitted, "unifiedDiff")), 120'000);
        prompt_input["leakage"] = initial_leakage;
        if (!docs_only.is_discarded()) prompt_input["docsOnly"] = docs_only;
        if (!docs_or_config_only.is_discarded()) prompt_input["docsOrConfigOnly"] = docs_or_config_only;
        if (!code_domain_required.is_discarded()) prompt_input["codeDomainRequired"] = code_domain_required;
        prompt_input["plan"] = plan;
        prompt_input["antipatterns"] = antipattern_perspective;
        const std::string base_prompt = build_reviewer_prompt(prompt_input);
        const std::optional<std::string> review_input_fingerprint =
            worktree_matches_head ? std::optional<std::string>(worktree_change_fingerprint(worktrees.head)) : std::nullopt;
        Json review_options = Json::object();
        if (!reviewer.is_discarded()) review_options["reviewer"] = reviewer;
        review_options["cwd"] = worktrees.head;
        review_options["prompt"] =
            js::truthy(member(&investigation, "ok"))
                ? base_prompt + "\n\nIndependent investigation findings:\n"
                      + js::slice_units(js::to_string(member(&investigation, "stdout")), 40'000)
                : base_prompt;
        review_options["timeoutMs"] = deps.reviewer_timeout_ms;
        if (const Json* judge = member(&review_strategy, "judge"); judge != nullptr) js::spread_into(review_options, *judge);
        const Json review_result = review_with_fallback(review_options);
        reviewer = opt(member(&review_result, "reviewer"));
        if (!js::truthy(member(&review_result, "ok"))) {
            const Json stage = "review";
            plain_error(reviewer_failure_error(&stage, &review_result));
        }
        if (review_input_fingerprint)
            worktree_matches_head = *review_input_fingerprint == worktree_change_fingerprint(worktrees.head);
        const Json* review_stdout = member(&review_result, "stdout");
        const Json antipatterns = antipattern_report_block(&antipattern_perspective, review_stdout);
        gate_input["antipatterns"] = antipatterns;
        {
            Json payload = Json::object();
            if (!reviewer.is_discarded()) payload["reviewer"] = reviewer;
            payload["plan"] = plan;
            payload["reviewerOutput"] = redacted_reviewer_output(review_stdout);
            payload["antipatterns"] = antipatterns;
            checkpoint("review", payload);
            steps.end(step::reviewer, {{"reviewer", js::to_string(ptr(reviewer))}, {"changed", !worktree_matches_head}});
        }
        worktree_matches_head = false;
        Json final_analysis = initial;
        Json reviewed = read_change_profile(worktrees.head, worktrees.merge_base);
        auto reviewed_flag = [&](const char* name) {
            return opt(member(member(&reviewed, "classification"), name));
        };
        Json final_docs_only = reviewed_flag("docsOnly");
        Json final_docs_or_config_only = reviewed_flag("docsOrConfigOnly");
        Json final_code_domain_required = reviewed_flag("codeDomainRequired");
        const Json submitted_now = classification_of(submitted);
        auto replan = [&](const Json& reviewed_classification) {
            Json next = change_kinds_differ(ptr(submitted_now), ptr(reviewed_classification))
                            ? logic::apply_cost_validation_mode(logic::plan_review(reviewed_classification, test_cases),
                                                                &settings)
                            : plan;
            next["reviewStrategy"] = review_strategy;
            return next;
        };
        Json final_plan = replan(classification_of(reviewed));
        Json final_security =
            js::equals(member(&initial_security, "status"), "skipped") && !logic::stage_enabled(&plan, "security_review")
                    && logic::stage_enabled(&final_plan, "security_review")
                ? skipped_security_scan(
                      "required only after the reviewer added executable content; covered by the pre-merge scan")
                : initial_security;
        Json final_ci = execute_tests(test_options(final_plan, true));
        if (!tests_passed(final_ci)) {
            worktree_matches_head = false;
            AutofixInput autofix_input;
            autofix_input.request = request;
            autofix_input.reviewer = reviewer;
            autofix_input.forced_review_model = forced_review_model;
            autofix_input.worktree_path = worktrees.head;
            autofix_input.merge_base = worktrees.merge_base;
            autofix_input.initial_ci = final_ci;
            autofix_input.test_options = test_options(final_plan, false);
            autofix_input.run_review = execute_review;
            autofix_input.run_tests = execute_tests;
            autofix_input.reviewer_timeout_ms = deps.reviewer_timeout_ms;
            const Json autofix = autofix_failing_tests(autofix_input);
            reviewer = opt(member(&autofix, "reviewer"));
            final_ci = opt(member(&autofix, "ci"));
            if (!tests_passed(final_ci)) {
                Json input = js::spread_copy(gate_input);
                input["finalAnalysis"] = final_analysis;
                if (!reviewer.is_discarded()) input["reviewer"] = reviewer;
                else input.erase("reviewer");
                input["contextSource"] = value_or(member(&author_context, "source"), Json("pr-only"));
                put(input, "reviewedHeadSha", member(&request, "headSha"));
                put(input, "reviewerOutput", review_stdout);
                input["leakage"] = initial_leakage;
                input["ci"] = final_ci;
                docs_fields(input);
                input["plan"] = final_plan;
                input["security"] = final_security;
                input["intentReviewCompleted"] = false;
                result = build_gate_result(input, env);
                result["humanQuestion"] = test_autofix_human_question(member(&autofix, "status"));
                return result;
            }
            reviewed = read_change_profile(worktrees.head, worktrees.merge_base);
            final_docs_only = reviewed_flag("docsOnly");
            final_docs_or_config_only = reviewed_flag("docsOrConfigOnly");
            final_code_domain_required = reviewed_flag("codeDomainRequired");
            const Json reviewed_classification = classification_of(reviewed);
            const bool plan_changed = change_kinds_differ(ptr(submitted_now), ptr(reviewed_classification));
            final_plan = replan(reviewed_classification);
            if (plan_changed) {
                final_ci = verify_autofix_plan(test_options(final_plan, false), execute_tests);
                if (js::equals(member(&final_security, "status"), "skipped")
                    && logic::stage_enabled(&final_plan, "security_review"))
                    final_security = skipped_security_scan(
                        "required only after autofix added executable content; covered by the pre-merge scan");
            }
        }
        const Json final_leakage = logic::scan_added_diff_for_leaks(str_or_empty(member(&reviewed, "unifiedDiff")));
        if (findings_of(final_leakage) > 0)
            plain_error("Opposite-model autofix introduced potential information leakage; changes were discarded before "
                        "commit or push.");
        if (!anatomia_unavailable) final_analysis = analyze_head();
        const std::string reviewed_head = commit_and_advance_autofix(worktrees.head, repo_path, request);
        const Json domain_review = logic::stage_enabled(&final_plan, "anatomia_domain_review");
        const bool needs_human =
            logic::needs_target_domain(&final_analysis,
                                       final_docs_or_config_only.is_discarded() ? nullptr : &final_docs_or_config_only,
                                       final_code_domain_required.is_discarded() ? nullptr : &final_code_domain_required,
                                       &domain_review)
            || js::to_string(review_stdout).find("PR_GATE_NEEDS_HUMAN") != std::string::npos;
        Json input = js::spread_copy(gate_input);
        input["finalAnalysis"] = final_analysis;
        if (!reviewer.is_discarded()) input["reviewer"] = reviewer;
        input["contextSource"] = value_or(member(&author_context, "source"), Json("pr-only"));
        input["reviewedHeadSha"] = reviewed_head;
        put(input, "unifiedDiff", member(&reviewed, "unifiedDiff"));
        put(input, "changedPaths", member(&reviewed, "changedPaths"));
        put(input, "reviewerOutput", review_stdout);
        input["leakage"] = final_leakage;
        input["ci"] = final_ci;
        if (!final_docs_only.is_discarded()) input["docsOnly"] = final_docs_only;
        if (!final_docs_or_config_only.is_discarded()) input["docsOrConfigOnly"] = final_docs_or_config_only;
        input["plan"] = final_plan;
        put(input, "classification", member(&reviewed, "classification"));
        input["security"] = final_security;
        input["intentReviewCompleted"] = true;
        result = build_gate_result(input, env);
        result["humanQuestion"] = needs_human
                                      ? Json(target_domain_question(member(&request, "repository"), member(&request, "number")))
                                      : Json(nullptr);
        return result;
    };
    try {
        result = body();
    } catch (...) {
        cleanup();
        throw;
    }
    cleanup();
    return result;
}

} // namespace revisor::worker
