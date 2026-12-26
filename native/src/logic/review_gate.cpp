// Domain: review-gate
#include "logic/review_gate.hpp"

#include "common/js_ops.hpp"
#include "common/js_value.hpp"
#include "logic/human_decision.hpp"
#include "logic/review_plan.hpp"

#include <cmath>
#include <string>
#include <vector>

namespace revisor::logic {
namespace {

using lapilli::Json;

bool is_advisory_gate(const Json* gate) {
    return js::equals(gate, "spec_linkage") || js::equals(gate, "coupling_delta") || js::equals(gate, "convention_drift");
}

const Json& array_of(const Json* value, const char* expression) {
    if (!js::is_array(value)) js::throw_type_error(std::string(expression) + " is not an array in revisor-native.");
    return *value;
}

double length_number(const Json* value) {
    Json storage;
    return js::to_number(js::length_of(value, storage));
}

std::string count(std::size_t n) { return js::number_to_string(static_cast<double>(n)); }

// Gate names as the JS array holds them (nullptr = undefined), so join writes them alike.
std::vector<const Json*> failed_gate_names(const Json* verify) {
    static const Json unspecified = "unspecified";
    std::vector<const Json*> failed;
    if (!js::truthy(verify) || js::truthy(js::get(verify, "pass"))) return failed;
    const Json* gates = js::get(verify, "gates");
    if (!js::nullish(gates)) {
        for (const Json& gate : array_of(gates, "verify.gates")) {
            const Json* pass = js::get(&gate, "pass");
            if (pass && *pass == false) failed.push_back(js::get(&gate, "gate"));
        }
    }
    if (failed.empty()) failed.push_back(&unspecified);
    return failed;
}

std::string join_names(const std::vector<const Json*>& names) {
    std::string out;
    for (std::size_t i = 0; i < names.size(); ++i) {
        if (i > 0) out += ", ";
        if (!js::nullish(names[i])) out += js::to_string(names[i]);
    }
    return out;
}

void push_unique(Json& list, const std::string& text) {
    for (const Json& item : list)
        if (item == text) return;
    list.push_back(text);
}

} // namespace

bool has_analyzable_changed_anchors(const Json* analysis) {
    const Json* domain = js::get(analysis, "domain");
    const Json* unassigned = js::get(domain, "unassignedAnchors");
    const Json* target_domains = js::get(domain, "targetDomains");
    const Json* changed_functions = js::get(js::get(analysis, "quality"), "changedFunctions");
    const bool domain_known = js::is_array(unassigned) && js::is_array(target_domains);
    const bool quality_known = js::is_array(changed_functions);
    if (!domain_known && !quality_known) return true;
    if (domain_known) {
        if (!unassigned->empty()) return true;
        for (const Json& target : *target_domains)
            if (length_number(js::get(&target, "changedAnchors")) > 0) return true;
    }
    return quality_known && !changed_functions->empty();
}

Json needs_target_domain_value(const Json* analysis, const Json* docs_or_config_only, const Json* code_domain_required,
                               const Json* domain_review_enabled) {
    if (domain_review_enabled && !js::truthy(domain_review_enabled)) return *domain_review_enabled;
    const Json* domain = js::get_strict(analysis, "domain", "analysis.domain");
    if (js::truthy(js::get_strict(domain, "hasTargetDomain", "analysis.domain.hasTargetDomain"))) return false;
    if (code_domain_required && !js::truthy(code_domain_required)) return *code_domain_required;
    if (docs_or_config_only && js::truthy(docs_or_config_only)) return false;
    return has_analyzable_changed_anchors(analysis);
}

bool needs_target_domain(const Json* analysis, const Json* docs_or_config_only, const Json* code_domain_required,
                         const Json* domain_review_enabled) {
    const Json value = needs_target_domain_value(analysis, docs_or_config_only, code_domain_required, domain_review_enabled);
    return js::truthy(&value);
}

Json dual_layer_findings(const Json* analysis) {
    Json findings = Json::array();
    const auto layer = [&](const Json* report, const char* list_key, const std::string& prefix, const std::string& suffix) {
        const Json* would_block = js::get(report, "wouldBlock");
        if (!js::truthy(report) || !(would_block && *would_block == true)) return;
        const Json* list = js::get(report, list_key);
        const std::size_t n = js::is_array(list) ? list->size() : 0;
        const Json* blocking = js::get(report, "blocking");
        findings.push_back(Json{{"message", prefix + count(n) + suffix},
                                {"blocking", js::equals(js::get(report, "mode"), "enforced") && blocking && *blocking == true}});
    };
    layer(js::get(js::get(analysis, "domain"), "dualLayer"), "unclassifiedAnchors", "Anatomia 二層ドメイン（プログラム）: ",
          " 件の変更アンカーが未分類");
    layer(js::get(js::get(analysis, "spec"), "dualLayer"), "unownedClauses", "Anatomia 二層ドメイン（業務）: ",
          " 件の仕様条項が未所有");
    return findings;
}

Json gate_outcome(const Json& input) {
    const Json* final_analysis = js::get(&input, "finalAnalysis");
    const Json* complexity = js::get(&input, "complexityScoreDelta");
    const Json* threshold = js::get(&input, "threshold");
    const Json* reviewer_output = js::get(&input, "reviewerOutput");
    const Json* leakage = js::get(&input, "leakage");
    const Json* ci_value = js::get(&input, "ci");
    const Json* docs_only_value = js::get(&input, "docsOnly");
    static const Json false_value = false;
    static const Json true_value = true;
    const Json* docs_only = docs_only_value ? docs_only_value : &false_value;
    const Json* docs_or_config_value = js::get(&input, "docsOrConfigOnly");
    const Json* docs_or_config_only = docs_or_config_value ? docs_or_config_value : docs_only;
    const Json* code_domain_value = js::get(&input, "codeDomainRequired");
    const Json* code_domain_required = code_domain_value ? code_domain_value : &true_value;
    const Json* domain_review_value = js::get(&input, "domainReviewEnabled");
    const bool domain_review_enabled = domain_review_value ? js::truthy(domain_review_value) : true;
    const Json* plan_value = js::get(&input, "plan");
    const Json* plan = plan_value;  // undefined and null both read as "no plan"
    const Json* security = js::get(&input, "security");
    const Json* human_value = js::get(&input, "humanReviewRequired");
    const bool human_review_required = human_value ? js::truthy(human_value) : false;

    Json reasons = Json::array();
    Json advisories = Json::array();
    const bool code_analysis = code_analysis_gating(plan);
    const Json& ci = array_of(ci_value, "ci");

    std::size_t errored = 0;
    std::vector<const Json*> skipped;
    for (const Json& test : ci) {
        const Json* status = js::get(&test, "status");
        if (js::equals(status, "failed")) {
            static const Json one = 1;
            const Json* failed = js::coalesce(js::get(&test, "failed"), &one);
            const Json* domain = js::get(&test, "domain");
            reasons.push_back(js::to_string(failed) + " 件の登録テストが失敗しました"
                              + (js::truthy(domain) ? " (" + js::to_string(domain) + ")" : std::string()));
        }
    }
    for (const Json& test : ci) {
        const Json* status = js::get(&test, "status");
        if (js::equals(status, "error")) ++errored;
        if (js::equals(status, "skipped")) skipped.push_back(&test);
    }
    if (errored > 0) reasons.push_back(count(errored) + " 件の登録テストが未実行です");
    if (!skipped.empty()) {
        std::size_t empty_bundles = 0;
        for (const Json* test : skipped) {
            const Json* domain = js::get(test, "domain");
            if (js::is_string(domain) && js::equals(js::get(test, "reason"), domain->get<std::string>() + " に登録テストが無い")) {
                advisories.push_back(domain->get<std::string>() + " に登録テストが無い");
                ++empty_bundles;
            }
        }
        const std::size_t planned = skipped.size() - empty_bundles;
        if (planned > 0) advisories.push_back(count(planned) + " 件の登録テストはレビュー計画に不要なため省略しました");
    }
    {
        Json unique = Json::array();
        for (const Json& test : ci) {
            const Json* advisory = js::get(&test, "advisory");
            if (js::is_string(advisory)) push_unique(unique, advisory->get<std::string>());
        }
        for (const Json& entry : unique) advisories.push_back(entry);
    }

    if (!domain_review_enabled) {
        advisories.push_back("Anatomia ドメインレビューはコスト検証モードのため省略しました");
    } else if (needs_target_domain(final_analysis, docs_or_config_only, code_domain_required, nullptr)) {
        reasons.push_back("対象ドメインが未設定です");
    } else if (!js::truthy(js::get_strict(js::get_strict(final_analysis, "domain", "finalAnalysis.domain"), "hasTargetDomain", "finalAnalysis.domain.hasTargetDomain"))) {
        advisories.push_back(js::truthy(docs_or_config_only)
                                 ? std::string("対象ドメインは不要です（")
                                       + (js::truthy(docs_only) ? "ドキュメントのみ" : "ドキュメント／設定のみ") + "の変更）"
                             : !js::truthy(code_domain_required) ? std::string("対象ドメインは不要です（プロダクションコードの変更なし）")
                                                                 : std::string("対象ドメインは不要です（解析可能な変更関数なし）"));
    }
    if (domain_review_enabled) {
        for (const Json& finding : dual_layer_findings(final_analysis))
            (finding["blocking"].get<bool>() ? reasons : advisories).push_back(finding["message"]);
    }
    const Json* quality = js::get_strict(final_analysis, "quality", "finalAnalysis.quality");
    const Json* orphans = js::get_strict(quality, "changedOrphans", "finalAnalysis.quality.changedOrphans");
    if (js::nullish(orphans)) js::get_strict(orphans, "length", "finalAnalysis.quality.changedOrphans.length");
    const double orphan_count = length_number(orphans);
    if (orphan_count > 0) advisories.push_back(js::number_to_string(orphan_count) + " 件の変更関数が孤立しています");

    const Json* architecture = js::get_strict(final_analysis, "architecture", "finalAnalysis.architecture");
    const std::vector<const Json*> failed_gates = failed_gate_names(js::get_strict(architecture, "verify", "verify"));
    std::vector<const Json*> blocking_gates;
    std::vector<const Json*> advisory_gates;
    for (const Json* gate : failed_gates) {
        if (code_analysis && !is_advisory_gate(gate)) blocking_gates.push_back(gate);
        if (!code_analysis || is_advisory_gate(gate)) advisory_gates.push_back(gate);
    }
    if (!blocking_gates.empty()) reasons.push_back("Anatomia ゲートが失敗しました: " + join_names(blocking_gates));
    if (!advisory_gates.empty()) advisories.push_back("Anatomia ゲートで所見があります: " + join_names(advisory_gates));

    const Json& violations = array_of(js::get_strict(architecture, "changedViolations", "changedViolations"),
                                      "finalAnalysis.architecture.changedViolations");
    std::size_t blocking_violations = 0;
    for (const Json& violation : violations)
        if (js::equals(js::get(&violation, "severity"), "error")) ++blocking_violations;
    if (blocking_violations > 0 && code_analysis)
        reasons.push_back(count(blocking_violations) + " 件の変更アーキテクチャルール違反が残っています");
    const std::size_t advisory_violations = code_analysis ? violations.size() - blocking_violations : violations.size();
    if (advisory_violations > 0)
        advisories.push_back(count(advisory_violations) + " 件の非ブロックのアーキテクチャルール違反が残っています");

    if (js::is_number(complexity)) {
        const double delta = complexity->get<double>();
        if (delta <= -js::to_number(threshold))
            advisories.push_back("複雑度スコアが " + js::number_to_string(std::fabs(delta)) + " ポイント低下しました");
    }
    if (human_review_required) {
        reasons.push_back(kGeniusHumanDecisionReason);
    } else {
        if (!js::is_string(reviewer_output))
            js::throw_type_error("reviewerOutput must be a string in revisor-native.");
        if (reviewer_output->get_ref<const std::string&>().find("PR_GATE_NEEDS_HUMAN") != std::string::npos)
            reasons.push_back("レビュアーが安全なドメイン／仕様定義に必要な情報が不足していると報告しました");
    }
    const Json* total = js::get_strict(leakage, "totalFindings", "leakage.totalFindings");
    if (js::to_number(total) > 0) reasons.push_back(js::to_string(total) + " 件の情報流出候補が残っています");
    if (js::truthy(security)) {
        const Json* status = js::get(security, "status");
        const Json* reason = js::get(security, "reason");
        if (js::equals(status, "findings")) {
            reasons.push_back(js::to_string(js::get(security, "totalFindings")) + " 件の '"
                              + js::to_string(js::get(security, "failOnSeverity")) + "' 以上のセキュリティ所見"
                              + (js::truthy(reason) ? " (" + js::to_string(reason) + ")" : std::string()));
        } else if (js::equals(status, "error")) {
            reasons.push_back("セキュリティスキャンが完了しませんでした: " + js::to_string(reason));
        } else if (js::equals(status, "skipped")) {
            if (!js::equals(reason, "disabled by settings"))
                advisories.push_back("セキュリティスキャンは省略しました: " + js::to_string(reason));
        } else if (!js::equals(status, "passed")) {
            reasons.push_back("セキュリティスキャンの結果を利用できません");
        }
    }
    return Json{{"reasons", std::move(reasons)}, {"advisories", std::move(advisories)}};
}

} // namespace revisor::logic
