// Domain: review-gate
#include "logic/merge_risk.hpp"

#include "common/js_ops.hpp"
#include "common/js_regex.hpp"
#include "common/js_value.hpp"
#include "logic/external_verification.hpp"
#include "logic/review_gate.hpp"

#include <cmath>
#include <limits>
#include <string>
#include <vector>

namespace revisor::logic {
namespace {

using lapilli::Json;

struct Band {
    const char* band;
    const char* label;
    double max;
};

constexpr Band kBands[] = {
    {"low", "低", 20},
    {"moderate", "中", 45},
    {"high", "高", 75},
    {"critical", "重大", std::numeric_limits<double>::infinity()},
};

const Band& band_of(double score) {
    for (const Band& band : kBands)
        if (score <= band.max) return band;
    return kBands[3];
}

double clamp(double value) { return js::math_max(0, js::math_min(100, js::math_round(value))); }

double sum_points(const Json& factors) {
    double total = 0;
    for (const Json& factor : factors) {
        const Json* points = js::get(&factor, "points");
        total += js::is_number(points) ? points->get<double>() : js::to_number(points);
    }
    return total;
}

const Json& array_of(const Json* value, const char* expression) {
    if (!js::is_array(value)) js::throw_type_error(std::string(expression) + " is not an array in revisor-native.");
    return *value;
}

const Json& defaulted_array(const Json* value, const char* expression) {
    static const Json empty = Json::array();
    return value == nullptr ? empty : array_of(value, expression);
}

int runtime_surface_points(const Json& surface) {
    if (js::equals(&surface, "migration")) return 35;
    if (js::equals(&surface, "entrypoint")) return 30;
    if (js::equals(&surface, "ui")) return 25;
    if (js::equals(&surface, "infra")) return 20;
    return 0;
}

double kind_surface_points(const Json& kind) {
    if (js::equals(&kind, "infra")) return 14;
    if (js::equals(&kind, "config")) return 8;
    if (js::equals(&kind, "code")) return 6;
    if (js::equals(&kind, "test") || js::equals(&kind, "generated") || js::equals(&kind, "asset")) return 2;
    if (js::equals(&kind, "docs")) return 0;
    return 6;
}

std::string count(std::size_t n) { return js::number_to_string(static_cast<double>(n)); }

Json factor(const std::string& code, double points, const std::string& detail) {
    return Json{{"code", code}, {"points", js::number(points)}, {"detail", detail}};
}

const js::JsRegex& complexity_advisory_pattern() {
    static const js::JsRegex pattern("^(複雑度スコアが |コールグラフ複雑度: |複雑度比較は旧集計を使用: )");
    return pattern;
}

} // namespace

Json risk_band_of(double score) {
    const Band& band = band_of(score);
    return Json{{"band", band.band}, {"label", band.label}, {"max", std::isinf(band.max) ? Json(nullptr) : js::number(band.max)}};
}

Json assess_runtime_verification(const Json& input) {
    const Json* classification = js::get(&input, "classification");
    const Json& test_cases = defaulted_array(js::get(&input, "testCases"), "testCases");
    const Json& ci = defaulted_array(js::get(&input, "ci"), "ci");
    const Json* reviewer_value = js::get(&input, "reviewerOutput");
    static const Json empty_text = "";
    const Json* reviewer_output = reviewer_value ? reviewer_value : &empty_text;
    const Json* architecture_value = js::get(&input, "architectureErrorCount");
    static const Json zero = 0;
    const Json* architecture_errors = architecture_value ? architecture_value : &zero;

    Json factors = Json::array();
    for (const Json& surface :
         array_of(js::get_strict(classification, "runtimeSurfaces", "classification.runtimeSurfaces"),
                  "classification.runtimeSurfaces")) {
        if (const int points = runtime_surface_points(surface))
            factors.push_back(factor("surface:" + js::to_string(&surface), points,
                                     js::to_string(&surface) + " に触れる変更は登録テストだけでは動作を保証できません"));
    }
    bool has_executable = false;
    for (const Json& kind : array_of(js::get(classification, "kinds"), "classification.kinds"))
        if (js::equals(&kind, "code") || js::equals(&kind, "infra") || js::equals(&kind, "config")) has_executable = true;
    std::vector<const Json*> runtime_names;
    for (const Json& test_case : test_cases) {
        const Json* runtime = js::get(&test_case, "runtime");
        if (runtime && *runtime == true) runtime_names.push_back(js::get(&test_case, "name"));
    }
    if (has_executable && runtime_names.empty())
        factors.push_back(factor("no_runtime_test_registered", 20, "runtime: true の登録テストケースがありません"));
    if (js::to_number(architecture_errors) > 0)
        factors.push_back(factor("architecture_error", 20,
                                 "severity=error のアーキテクチャ違反 " + js::to_string(architecture_errors) + " 件"));
    if (js::to_string(reviewer_output).find(kRuntimeCheckMarker) != std::string::npos)
        factors.push_back(factor("reviewer_marker", 30, "レビュアーが動作確認を要求しました"));

    Json evidence = Json::array();
    std::string evidence_text;
    for (const Json& entry : ci) {
        const Json* name = js::get(&entry, "name");
        bool known = false;
        for (const Json* runtime_name : runtime_names)
            if (js::strict_equals(runtime_name, name)) known = true;
        if (!known || !js::equals(js::get(&entry, "status"), "passed")) continue;
        if (!evidence.empty()) evidence_text += ", ";
        if (!js::nullish(name)) evidence_text += js::to_string(name);
        evidence.push_back(name ? *name : Json(nullptr));
    }
    const double raw = sum_points(factors);
    if (!evidence.empty())
        factors.push_back(factor("runtime_test_passed", -js::math_min(40, raw), "動作テスト " + evidence_text + " が通過しました"));
    const double score = clamp(sum_points(factors));
    return Json{{"score", js::number(score)}, {"required", score >= 25}, {"factors", std::move(factors)}, {"evidence", std::move(evidence)}};
}

Json assess_merge_risk(const Json& input) {
    const Json* classification = js::get(&input, "classification");
    const Json* reasons_value = js::get(&input, "reasons");
    const Json* advisories_value = js::get(&input, "advisories");
    const Json* analysis = js::get(&input, "analysis");
    const Json* leakage = js::get(&input, "leakage");
    const Json& ci = defaulted_array(js::get(&input, "ci"), "ci");
    const Json* runtime = js::get(&input, "runtimeVerification");
    const Json* plan = js::get(&input, "plan");
    const Json* docs_only = js::get(&input, "docsOnly");

    Json factors = Json::array();
    const auto add = [&](const char* code, double points, const std::string& detail) {
        if (points > 0) factors.push_back(factor(code, points, detail));
    };

    if (js::truthy(leakage) && js::to_number(js::get(leakage, "totalFindings")) > 0)
        add("leakage", 100, "情報流出候補 " + js::to_string(js::get(leakage, "totalFindings")) + " 件");
    std::size_t failed = 0;
    for (const Json& entry : ci)
        if (js::equals(js::get(&entry, "status"), "failed")) ++failed;
    add("failed_tests", failed > 0 ? 40 : 0, "登録テスト " + count(failed) + " 件が失敗");

    const Json* architecture = js::get(analysis, "architecture");
    const Json& violations = defaulted_array(js::nullish(js::get(architecture, "changedViolations")) ? nullptr
                                                                                                     : js::get(architecture, "changedViolations"),
                                             "changedViolations");
    std::size_t errors = 0;
    for (const Json& entry : violations)
        if (js::equals(js::get(&entry, "severity"), "error")) ++errors;
    add("architecture_error", js::math_min(60, static_cast<double>(errors) * 20),
        "severity=error のアーキテクチャ違反 " + count(errors) + " 件");
    const std::size_t lesser = violations.size() - errors;
    add("architecture_advisory", js::math_min(12, static_cast<double>(lesser) * 4),
        "error 未満のアーキテクチャ違反 " + count(lesser) + " 件");

    const Json* domain = js::get(analysis, "domain");
    const Json* has_target = js::get(domain, "hasTargetDomain");
    const Json* code_domain = js::get(classification, "codeDomainRequired");
    if (js::truthy(domain) && has_target && *has_target == false && !(code_domain && *code_domain == false)
        && !js::truthy(docs_only) && has_analyzable_changed_anchors(analysis))
        add("missing_domain", 20, "対象ドメインが未定義です");

    const Json* orphans_value = js::get(js::get(analysis, "quality"), "changedOrphans");
    static const Json no_orphans = Json::array();
    const Json* orphans = js::nullish(orphans_value) ? &no_orphans : orphans_value;
    Json length_storage;
    const Json* orphan_length = js::length_of(orphans, length_storage);
    add("orphans", js::math_min(12, js::to_number(orphan_length) * 4), "孤立した変更関数 " + js::to_string(orphan_length) + " 件");

    const Json* changed_lines = js::get_strict(classification, "changedLines", "classification.changedLines");
    const Json* changed_files = js::get(classification, "changedFiles");
    add("diff_size",
        js::math_min(18, std::floor(js::to_number(changed_lines) / 150) * 3 + std::floor(js::to_number(changed_files) / 5) * 2),
        js::to_string(changed_files) + " ファイル / " + js::to_string(changed_lines) + " 行の変更");
    const Json& kinds = array_of(js::get(classification, "kinds"), "classification.kinds");
    double surface = 0;
    for (const Json& kind : kinds) surface = js::math_max(surface, kind_surface_points(kind));
    const std::string kinds_text = js::join(kinds, "/");
    add("change_surface", surface, "変更種別 " + (kinds_text.empty() ? std::string("(なし)") : kinds_text));

    if (js::truthy(js::get(runtime, "required"))) {
        add("runtime_verification", 20, "人間による動作確認が必要な変更です");
    } else if (js::to_number(js::get(runtime, "score")) > 0) {
        add("runtime_verification", js::math_min(8, js::math_round(js::to_number(js::get(runtime, "score")) / 5)),
            "動作確認の必要性が部分的に残ります");
    }
    const Json* skips_value = js::get(plan, "advisedSkips");
    static const Json no_skips = Json::array();
    const Json* skips = js::nullish(skips_value) ? &no_skips : skips_value;
    Json skips_storage;
    const Json* skips_length = js::length_of(skips, skips_storage);
    add("advised_skips", js::math_min(9, js::to_number(skips_length) * 3),
        "管制プランナーが " + js::to_string(skips_length) + " 件のステージを省略");

    const Json& reasons = defaulted_array(reasons_value, "reasons");
    if (!reasons.empty()) add("blocking_reasons", 100, "マージブロック理由 " + count(reasons.size()) + " 件");
    std::size_t risk_advisories = 0;
    for (const Json& entry : defaulted_array(advisories_value, "advisories"))
        if (!complexity_advisory_pattern().test(js::to_string(&entry))) ++risk_advisories;
    add("advisories", js::math_min(6, static_cast<double>(risk_advisories) * 2), "所見 " + count(risk_advisories) + " 件");

    const double score = clamp(sum_points(factors));
    const Band& band = band_of(score);
    return Json{{"score", js::number(score)}, {"band", band.band}, {"bandLabel", band.label}, {"factors", std::move(factors)}};
}

Json effective_merge_risk(const Json* pull_request) {
    const Json* risk = js::get_strict(pull_request, "mergeRisk", "pullRequest.mergeRisk");
    if (!js::truthy(risk) || !external_verification_clears(pull_request)) return risk ? *risk : Json(nullptr);
    const Json* stored_value = js::get(risk, "factors");
    static const Json no_factors = Json::array();
    const Json& stored = js::nullish(stored_value) ? no_factors : array_of(stored_value, "risk.factors");
    Json factors = Json::array();
    for (const Json& entry : stored)
        if (!js::equals(js::get(&entry, "code"), "runtime_verification")) factors.push_back(entry);
    if (factors.size() == stored.size()) return *risk;
    const Json* verification = js::get(pull_request, "externalVerification");
    factors.push_back(Json{{"code", "external_verification_cleared"},
                           {"points", 0},
                           {"detail", "外部保証 " + js::to_string(js::get(verification, "source")) + " / "
                                          + js::to_string(js::get(verification, "by")) + " / "
                                          + js::to_string(js::get(verification, "runId")) + " により動作確認を解除"}});
    const double score = clamp(sum_points(factors));
    const Band& band = band_of(score);
    Json out = *risk;
    out["score"] = js::number(score);
    out["band"] = band.band;
    out["bandLabel"] = band.label;
    out["factors"] = std::move(factors);
    return out;
}

} // namespace revisor::logic
