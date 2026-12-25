// Domain: review-plan
#include "worker/review_runner.hpp"

#include "cli/catalog.hpp"
#include "cli/config_store.hpp"
#include "common/js_date.hpp"
#include "common/js_json.hpp"
#include "common/js_ops.hpp"
#include "common/js_string.hpp"
#include "common/js_value.hpp"
#include "logic/complexity_comparison.hpp"
#include "logic/confidential_terms.hpp"
#include "logic/leakage.hpp"
#include "logic/merge_risk.hpp"
#include "logic/review_gate.hpp"
#include "logic/review_plan.hpp"
#include "worker/registered_checks.hpp"
#include "worker/review_tools.hpp"
#include "worker/workspace.hpp"

#include <cstdint>
#include <future>
#include <iostream>
#include <optional>

namespace revisor::worker {
namespace {

[[noreturn]] void plain_error(const std::string& message) { throw js::ThrownError("Error", message); }

const Json* member(const Json* value, std::string_view key) { return js::get(value, key); }

bool is_string(const Json* value) { return value != nullptr && value->is_string(); }

std::string str_or_empty(const Json* value) { return is_string(value) ? value->get<std::string>() : ""; }

bool is_true(const Json* value) { return value != nullptr && value->is_boolean() && value->get<bool>(); }

/** A JS value that may be undefined: a discarded Json stands for undefined. */
Json opt(const Json* value) { return value == nullptr ? Json(Json::value_t::discarded) : *value; }
/** The pointer form of a value that may be undefined. */
const Json* ptr(const Json& value) { return value.is_discarded() ? nullptr : &value; }
/** A destructuring default: applies only when the value is undefined. */
Json value_or_undefined(const Json* value, const Json& fallback) { return value == nullptr ? fallback : *value; }
/** `key: value` in an object literal: an undefined value leaves the key out. */

/** `{ key: value }` where an undefined value (nullptr) leaves the key out. */
void put(Json& object, const std::string& key, const Json* value) {
    if (value != nullptr) object[key] = *value;
}

/** `{ ...base, ...extra }`. */
Json value_or(const Json* value, const Json& fallback) { return js::nullish(value) ? fallback : *value; }

Json env_json(const cli::Env& env) {
    Json out = Json::object();
    for (const auto& [name, value] : env.list()) out[name] = value;
    return out;
}

double findings_of(const Json& leakage) {
    const Json* total = member(&leakage, "totalFindings");
    return js::to_number(total);
}

bool contains_json(const std::vector<Json>& values, std::string_view text) {
    for (const Json& value : values)
        if (js::equals(&value, text)) return true;
    return false;
}

// ---- helpers of runner.mjs ----

bool change_kinds_differ(const Json* before, const Json* after) {
    const Json before_kinds = value_or(member(before, "kinds"), Json::array());
    const Json after_kinds = value_or(member(after, "kinds"), Json::array());
    Json storage_before;
    Json storage_after;
    const Json* before_length = js::length_of(&before_kinds, storage_before);
    const Json* after_length = js::length_of(&after_kinds, storage_after);
    if (!js::strict_equals(before_length, after_length)) return true;
    if (!before_kinds.is_array()) return false;
    for (const Json& kind : before_kinds)
        if (!after_kinds.is_array() || !js::includes(after_kinds, &kind)) return true;
    return false;
}

Json verify_autofix_plan(const Json& options, const std::function<Json(const Json&)>& run_tests) {
    const Json ci = run_tests(options);
    if (!tests_passed(ci))
        plain_error("Test autofix changed the review plan and the newly selected registered tests do not pass.");
    return ci;
}

std::string worktree_change_fingerprint(const std::string& cwd) {
    const std::string diff = git(cwd, {"diff", "--binary", "HEAD", "--"});
    const std::string untracked = git(cwd, {"ls-files", "--others", "--exclude-standard", "-z"});
    Json hashes = Json::array();
    std::size_t start = 0;
    for (std::size_t i = 0; i <= untracked.size(); ++i) {
        if (i == untracked.size() || untracked[i] == '\0') {
            const std::string path = untracked.substr(start, i - start);
            if (!path.empty()) hashes.push_back(Json::array({path, git(cwd, {"hash-object", "--", path})}));
            start = i + 1;
        }
    }
    Json value = Json::object();
    value["diff"] = diff;
    value["hashes"] = hashes;
    return lapilli::json::stringify(value);
}

std::string test_autofix_human_question(const Json* status) {
    if (js::equals(status, "model_failed"))
        return "自動テスト修正モデルが失敗しました。記録済みの登録テスト結果を確認してください";
    if (js::equals(status, "stalled"))
        return "自動テスト修正で進展がありません。失敗したテストまたは環境を確認してください";
    return "制限回数の自動テスト修正後も登録テストが失敗しています";
}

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

Json autofix_failing_tests(const AutofixInput& input) {
    Json active_reviewer = input.reviewer;
    const Json outcome = run_test_autofix_loop(
        input.initial_ci,
        [&](const Json& ci, int attempt, int max_attempts) {
            const std::string before = worktree_change_fingerprint(input.worktree_path);
            Json options = Json::object();
            options["reviewer"] = active_reviewer;
            options["cwd"] = input.worktree_path;
            const Json attempt_json = attempt;
            const Json max_json = max_attempts;
            options["prompt"] = build_test_autofix_prompt(&input.request, &ci, &attempt_json, &max_json);
            options["timeoutMs"] = input.reviewer_timeout_ms;
            options["purpose"] = "auxiliary";
            options["effort"] = "low";
            Json result = run_review_with_capacity_fallback(options, input.run_review, input.forced_review_model);
            const Json* reviewer = member(&result, "reviewer");
            active_reviewer = opt(reviewer);
            if (!js::truthy(member(&result, "ok"))) {
                result["changed"] = false;
                return result;
            }
            const Json profile = read_change_profile(input.worktree_path, input.merge_base);
            const Json leakage = logic::scan_added_diff_for_leaks(str_or_empty(member(&profile, "unifiedDiff")));
            if (findings_of(leakage) > 0)
                plain_error("Test autofix introduced potential information leakage; changes were discarded before "
                            "commit or push.");
            const std::string after = worktree_change_fingerprint(input.worktree_path);
            result["changed"] = before != after;
            return result;
        },
        [&] { return input.run_tests(input.test_options); });
    Json out = js::spread_copy(outcome);
    if (active_reviewer.is_discarded()) out.erase("reviewer");
    else out["reviewer"] = active_reviewer;
    return out;
}

/** reviewSecurityScan({ runSecurity, worktrees, leakage, ci, settings, plan }). */
Json review_security_scan(const std::function<Json(const Json&)>& run_security, const Worktrees& worktrees,
                          const Json& leakage, const Json& ci, const Json& settings, const Json& plan) {
    if (!logic::stage_enabled(&plan, "security_review")) return skipped_security_scan("レビュー計画に不要なため");
    if (findings_of(leakage) > 0) return skipped_security_scan("情報流出検査でブロックされたため");
    if (!tests_passed(ci)) return skipped_security_scan("登録テストが失敗したため");
    Json options = Json::object();
    options["worktreePath"] = worktrees.head;
    options["diffBase"] = worktrees.merge_base;
    options["settings"] = settings;
    return run_security(options);
}

Json previous_analysis(const Json* previous_review) {
    const Json* anatomia = member(previous_review, "anatomia");
    const Json* domain = member(anatomia, "domain");
    const Json* quality = member(anatomia, "quality");
    const Json* architecture = member(anatomia, "architecture");
    if (!js::truthy(domain) || !js::truthy(quality) || !js::truthy(architecture)) return nullptr;
    Json out = Json::object();
    out["domain"] = *domain;
    out["quality"] = *quality;
    out["architecture"] = *architecture;
    return out;
}

/** buildGateResult(input) with JS's destructuring defaults: a missing key is undefined. */
Json build_gate_result(const Json& input, const Json& env) {
    const Json* request = member(&input, "request");
    const Json* first_analysis = member(&input, "firstAnalysis");
    const Json* final_analysis = member(&input, "finalAnalysis");
    const Json* baseline = member(&input, "baseline");
    const Json reviewer_output = value_or_undefined(member(&input, "reviewerOutput"), Json(""));
    const Json* leakage = member(&input, "leakage");
    const Json* ci = member(&input, "ci");
    const Json docs_only = value_or_undefined(member(&input, "docsOnly"), Json(false));
    const Json docs_or_config_only = value_or_undefined(member(&input, "docsOrConfigOnly"), docs_only);
    const Json* plan = member(&input, "plan");
    const Json* classification = member(&input, "classification");
    const Json* security = member(&input, "security");
    const Json human_review_required = value_or_undefined(member(&input, "humanReviewRequired"), Json(false));
    const Json genius_guidance = value_or_undefined(member(&input, "geniusGuidance"), Json(nullptr));
    const Json antipatterns = value_or_undefined(member(&input, "antipatterns"), Json(nullptr));
    const Json intent_review_completed = value_or_undefined(member(&input, "intentReviewCompleted"), Json(false));
    const Json anatomia_gate = value_or_undefined(member(&input, "anatomiaGate"), Json(nullptr));
    const Json analysis_source = value_or_undefined(member(&input, "analysisSource"), Json("anatomia-cli"));
    const Json additional_reasons = value_or_undefined(member(&input, "additionalReasons"), Json::array());
    const Json additional_advisories = value_or_undefined(member(&input, "additionalAdvisories"), Json::array());
    const Json unified_diff = value_or_undefined(member(&input, "unifiedDiff"), Json(nullptr));
    const Json changed_paths = value_or_undefined(member(&input, "changedPaths"), Json::array());

    const Json* baseline_quality = member(baseline, "quality");
    const Json comparison = logic::compare_complexity(baseline_quality, member(final_analysis, "quality"));
    const Json* delta = member(&comparison, "delta");
    const Json* pull_request = member(request, "pullRequest");
    const Json* repository = member(request, "repository");
    const Json confidential = logic::configured_confidential_terms_outcome(
        unified_diff, changed_paths, value_or(pull_request, Json(nullptr)), value_or(repository, Json(nullptr)), env);

    Json gate_input = Json::object();
    put(gate_input, "finalAnalysis", final_analysis);
    put(gate_input, "complexityScoreDelta", delta);
    put(gate_input, "threshold", member(&input, "complexityDropThreshold"));
    gate_input["reviewerOutput"] = reviewer_output;
    put(gate_input, "leakage", leakage);
    put(gate_input, "ci", ci);
    gate_input["docsOnly"] = docs_only;
    gate_input["docsOrConfigOnly"] = docs_or_config_only;
    gate_input["codeDomainRequired"] = value_or(member(classification, "codeDomainRequired"), Json(true));
    gate_input["domainReviewEnabled"] = logic::stage_enabled(plan, "anatomia_domain_review");
    put(gate_input, "plan", plan);
    put(gate_input, "security", security);
    gate_input["humanReviewRequired"] = human_review_required;
    const Json outcome = logic::gate_outcome(gate_input);
    Json advisories = value_or(member(&outcome, "advisories"), Json::array());
    if (logic::code_analysis_gating(plan)) {
        if (js::equals(member(&comparison, "mode"), "matched-functions")) {
            advisories.push_back("コールグラフ複雑度: " + js::to_string(member(&comparison, "compared")) + " 件が対応、"
                                 + js::to_string(member(&comparison, "added")) + " 件を追加、"
                                 + js::to_string(member(&comparison, "removed")) + " 件を削除; 新しい最大値 "
                                 + js::to_string(member(&comparison, "addedMaximum")));
        } else {
            advisories.push_back("複雑度比較は旧集計を使用: " + js::to_string(member(&comparison, "reason")));
        }
    }
    Json reasons = Json::array();
    auto add_reason = [&reasons](const Json& reason) {
        for (const Json& existing : reasons)
            if (js::strict_equals(&existing, &reason)) return;
        reasons.push_back(reason);
    };
    for (const Json& reason : value_or(member(&outcome, "reasons"), Json::array())) add_reason(reason);
    if (additional_reasons.is_array())
        for (const Json& reason : additional_reasons) add_reason(reason);
    const Json* confidential_reason = member(&confidential, "reason");
    if (js::truthy(confidential_reason)) add_reason(*confidential_reason);

    int architecture_errors = 0;
    if (logic::code_analysis_gating(plan)) {
        const Json* violations = member(member(final_analysis, "architecture"), "changedViolations");
        if (violations != nullptr && violations->is_array())
            for (const Json& violation : *violations)
                if (js::equals(member(&violation, "severity"), "error")) architecture_errors += 1;
    }
    Json runtime_input = Json::object();
    put(runtime_input, "classification", classification);
    put(runtime_input, "testCases", member(request, "testCases"));
    put(runtime_input, "ci", ci);
    runtime_input["reviewerOutput"] = reviewer_output;
    runtime_input["architectureErrorCount"] = architecture_errors;
    const Json runtime_verification = logic::assess_runtime_verification(runtime_input);
    Json risk_input = Json::object();
    put(risk_input, "classification", classification);
    risk_input["reasons"] = reasons;
    risk_input["advisories"] = advisories;
    put(risk_input, "analysis", final_analysis);
    put(risk_input, "complexityScoreDelta", delta);
    put(risk_input, "leakage", leakage);
    put(risk_input, "ci", ci);
    risk_input["runtimeVerification"] = runtime_verification;
    put(risk_input, "plan", plan);
    risk_input["docsOnly"] = docs_only;
    const Json merge_risk = logic::assess_merge_risk(risk_input);

    Json result = Json::object();
    result["conclusion"] = reasons.empty() ? "success" : "action_required";
    put(result, "reviewMode", member(request, "reviewMode"));
    put(result, "reviewer", member(&input, "reviewer"));
    result["reviewerOutput"] = redacted_reviewer_output(&reviewer_output);
    result["intentReviewCompleted"] = intent_review_completed;
    put(result, "contextSource", member(&input, "contextSource"));
    result["analysisSource"] = analysis_source;
    put(result, "originalHeadSha", member(request, "headSha"));
    put(result, "reviewedHeadSha", member(&input, "reviewedHeadSha"));
    put(result, "plan", plan);
    if (js::truthy(first_analysis)) {
        Json initial = Json::object();
        put(initial, "project", member(member(first_analysis, "project"), "id"));
        const Json* analysis = member(first_analysis, "analysis");
        put(initial, "files", member(analysis, "files"));
        put(initial, "functions", member(analysis, "functions"));
        put(initial, "cacheHit", member(analysis, "cacheHit"));
        result["initialAnalysis"] = initial;
    } else {
        result["initialAnalysis"] = nullptr;
    }
    put(result, "analysis", final_analysis);
    const Json* baseline_complexity = member(baseline_quality, "complexity");
    if (js::truthy(baseline)) put(result, "baselineComplexityScore", member(baseline_complexity, "score"));
    else result["baselineComplexityScore"] = nullptr;
    result["baselineComplexityFunctionCount"] = value_or(member(baseline_complexity, "functions"), Json(nullptr));
    result["baselineFunctionComplexity"] = value_or(member(baseline_quality, "functionComplexity"), Json(nullptr));
    result["complexityComparison"] = comparison;
    put(result, "complexityScoreDelta", delta);
    put(result, "initialLeakage", member(&input, "initialLeakage"));
    put(result, "leakage", leakage);
    put(result, "ci", ci);
    put(result, "security", security);
    result["reasons"] = reasons;
    Json all_advisories = advisories;
    if (additional_advisories.is_array())
        for (const Json& advisory : additional_advisories) all_advisories.push_back(advisory);
    if (is_true(member(&anatomia_gate, "unavailable"))) {
        const Json* message = member(&anatomia_gate, "message");
        all_advisories.push_back(message == nullptr ? Json() : *message);
    }
    const Json* confidential_advisory = member(&confidential, "advisory");
    if (js::truthy(confidential_advisory)) all_advisories.push_back(*confidential_advisory);
    result["advisories"] = all_advisories;
    result["runtimeVerification"] = runtime_verification;
    result["mergeRisk"] = merge_risk;
    result["geniusGuidance"] = genius_guidance;
    result["anatomiaGate"] = anatomia_gate;
    result["antipatterns"] = antipatterns;
    return result;
}

Json build_anatomia_blocked_result(Json input, const Json& env) {
    const Json* gate = member(&input, "gate");
    if (!input.contains("leakage")) put(input, "leakage", member(&input, "initialLeakage"));
    if (!input.contains("ci")) input["ci"] = Json::array();
    if (!input.contains("reviewer")) input["reviewer"] = "skipped";
    if (!input.contains("contextSource")) input["contextSource"] = "anatomia-review-gate";
    Json gate_input = Json::object();
    put(gate_input, "request", member(&input, "request"));
    gate_input["firstAnalysis"] = nullptr;
    put(gate_input, "finalAnalysis", member(gate, "analysis"));
    gate_input["baseline"] = nullptr;
    put(gate_input, "reviewer", member(&input, "reviewer"));
    put(gate_input, "contextSource", member(&input, "contextSource"));
    put(gate_input, "reviewedHeadSha", member(member(&input, "request"), "headSha"));
    gate_input["unifiedDiff"] = value_or_undefined(member(&input, "unifiedDiff"), Json(nullptr));
    gate_input["changedPaths"] = value_or_undefined(member(&input, "changedPaths"), Json::array());
    for (const char* name : {"complexityDropThreshold", "initialLeakage", "leakage", "ci", "docsOnly",
                             "docsOrConfigOnly", "plan", "classification"})
        put(gate_input, name, member(&input, name));
    gate_input["security"] = nullptr;
    put(gate_input, "anatomiaGate", gate);
    put(gate_input, "additionalReasons", member(gate, "reasons"));
    Json result = build_gate_result(gate_input, env);
    result["humanQuestion"] = "LLM レビューを開始する前に Anatomia レビューゲート違反を解消してください";
    return result;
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

using Checkpoint = std::function<void(const std::string& stage, const Json& payload)>;

// ---- the units of the review's chain (spec/interface/local-pr.md, 「審査の単位」) ----

/** LocalPrReporter::review_step's `step` names. */
namespace step {
constexpr const char* workspace = "workspace";
constexpr const char* narrative = "narrative";
constexpr const char* checks = "checks";
constexpr const char* leakage = "checks/leakage";
constexpr const char* analysis = "checks/analysis";
constexpr const char* analysis_head = "checks/analysis/head";
constexpr const char* analysis_baseline = "checks/analysis/baseline";
constexpr const char* tests = "checks/tests";
constexpr const char* security = "checks/security";
constexpr const char* reviewer = "checks/reviewer";
} // namespace step

/** Says where one review is. A step that is not begun, or has ended, is not ended (again): the tree drops it. */
class StepReport {
public:
    StepReport(const RecordCall& report, const Json& request) : report_(report), request_(request) {}

    void begin(const char* name) const { send("begun", name, nullptr); }
    void end(const char* name, const Json& result) const { send("ended", name, &result); }

private:
    void send(const char* type, const char* name, const Json* result) const {
        if (!report_) return;
        Json record = Json::object();
        for (const char* key : {"localPrId", "jobId", "headSha"}) put(record, key, member(&request_, key));
        record["type"] = type;
        record["step"] = name;
        put(record, "result", result);
        report_stage_completed(report_, record);
    }

    const RecordCall& report_;
    const Json& request_;
};

std::size_t size_of(const Json* value) { return js::is_array(value) ? value->size() : 0; }

Json analysis_counts(const Json& analysis) {
    Json out = Json::object();
    const Json* functions = member(member(member(&analysis, "quality"), "complexity"), "functions");
    if (functions != nullptr && functions->is_number()) out["functions"] = static_cast<std::int64_t>(functions->get<double>());
    out["violations"] = size_of(member(member(&analysis, "architecture"), "changedViolations"));
    return out;
}

/** The registered checks by their status. */
Json test_counts(const Json& ci) {
    std::size_t passed = 0;
    std::size_t skipped = 0;
    if (ci.is_array()) {
        for (const Json& check : ci) {
            if (js::equals(member(&check, "status"), "passed")) ++passed;
            if (js::equals(member(&check, "status"), "skipped")) ++skipped;
        }
    }
    const std::size_t total = size_of(&ci);
    return {{"total", total}, {"passed", passed}, {"failed", total - passed - skipped}, {"skipped", skipped}};
}

Json leakage_counts(const Json& leakage) { return {{"findings", static_cast<std::int64_t>(findings_of(leakage))}}; }

Json security_outcome(const Json& security) {
    Json out = Json::object();
    if (const Json* total = member(&security, "totalFindings"); total != nullptr && total->is_number()) {
        out["findings"] = static_cast<std::int64_t>(total->get<double>());
    }
    out["status"] = js::to_string(member(&security, "status"));
    return out;
}

// ---- runPartialVerification ----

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
    const StepReport* steps = nullptr;
};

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

} // namespace

// ---- runReviewWithCapacityFallback ----

Json run_review_with_capacity_fallback(const Json& options, const ReviewCall& execute, const Json* forced_model) {
    if (!execute) js::throw_type_error("A reviewer executor function is required.");
    if (js::equals(member(&options, "purpose"), "auxiliary")) {
        Json call_options = js::spread_copy(options);
        call_options["forcedModel"] = "";
        call_options["forcedEffort"] = "";
        Json result = execute(call_options);
        if (js::nullish(ptr(result))) js::get_strict(ptr(result), "reviewer", "result.reviewer");
        result = js::spread_copy(result);
        if (js::nullish(member(&result, "reviewer"))) {
            const Json* reviewer = member(&options, "reviewer");
            if (reviewer != nullptr) result["reviewer"] = *reviewer;
            else if (result.contains("reviewer")) result.erase("reviewer");
        }
        return result;
    }
    const std::optional<std::string> forced_reviewer = forced_reviewer_for(forced_model);
    const Json* given = member(&options, "reviewer");
    const Json reviewer = forced_reviewer ? Json(*forced_reviewer) : opt(given);
    auto with_reviewer = [](const Json& source, const Json& value) {
        Json result = js::spread_copy(source);
        if (value.is_discarded()) result.erase("reviewer");
        else result["reviewer"] = value;
        return result;
    };
    Json first_options = js::spread_copy(options);
    if (reviewer.is_discarded()) first_options.erase("reviewer");
    else first_options["reviewer"] = reviewer;
    const Json first = execute(first_options);
    if (js::nullish(ptr(first))) js::get_strict(ptr(first), "ok", "first.ok");
    if (js::truthy(member(&first, "ok")) || !reviewer_capacity_unavailable(first)) return with_reviewer(first, reviewer);
    if (forced_reviewer) return with_reviewer(first, reviewer);
    const Json alternate = alternate_reviewer(reviewer.is_string() ? reviewer.get<std::string>() : js::to_string(&reviewer));
    Json second_options = js::spread_copy(options);
    second_options["reviewer"] = alternate;
    return with_reviewer(execute(second_options), alternate);
}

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
