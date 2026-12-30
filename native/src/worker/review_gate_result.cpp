// Domain: review-plan
#include "worker/review_gate_result.hpp"

#include "common/js_ops.hpp"
#include "logic/complexity_comparison.hpp"
#include "logic/confidential_terms.hpp"
#include "logic/merge_risk.hpp"
#include "logic/review_gate.hpp"
#include "logic/review_plan.hpp"
#include "worker/review_report.hpp"
#include "worker/review_runner_support.hpp"
#include "worker/support.hpp"

namespace revisor::worker {

using namespace detail;

namespace {

/** A destructuring default: applies only when the value is undefined. */
Json value_or_undefined(const Json* value, const Json& fallback) { return value == nullptr ? fallback : *value; }

} // namespace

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

} // namespace revisor::worker
