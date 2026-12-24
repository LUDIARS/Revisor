// Domain: local-pr-lifecycle
#include "logic/pr_disposition.hpp"

#include "common/js_ops.hpp"
#include "common/js_value.hpp"
#include "logic/external_verification.hpp"
#include "logic/human_decision.hpp"
#include "logic/merge_risk.hpp"

#include <algorithm>
#include <cmath>
#include <string>
#include <vector>

namespace revisor::logic {
namespace {

using lapilli::Json;

// [...new Set(blockers)]: reasons and the human question go in as the record holds them.
void push_unique(Json& list, const Json& value) {
    if (!js::includes(list, &value)) list.push_back(value);
}

std::string classify_decision(const Json& pull_request, const Json& blockers) {
    const Json* status = js::get(&pull_request, "status");
    const Json* check = js::get(&pull_request, "checkStatus");
    if (js::equals(status, "merged")) return "merged";
    if (js::equals(status, "closed")) return "closed";
    if (js::equals(check, "queued") || js::equals(check, "running")) return "in_review";
    if (js::equals(check, "failed")) return "failed";
    if (has_concrete_review_failure(&pull_request)) return "failed";
    if (!js::equals(check, "test_ok")) return "needs_human";
    return blockers.empty() ? "auto_ok" : "needs_human";
}

Json blockers_of(const Json& pull_request, const Json* risk_threshold, bool require_runtime_clear,
                                     const Json& risk) {
    Json blockers = Json::array();
    const Json* check = js::get(&pull_request, "checkStatus");
    const Json* error = js::get(&pull_request, "error");
    if ((js::equals(check, "failed") || js::equals(check, "action_required")) && js::truthy(error))
        blockers.push_back(js::to_string(error));
    const Json* merge_error = js::get(&pull_request, "mergeError");
    if (js::truthy(merge_error)) blockers.push_back(js::to_string(merge_error));
    const Json* reassessment = js::get(js::get(&pull_request, "riskReassessment"), "state");
    if (js::equals(reassessment, "held") || js::equals(reassessment, "failed") || js::equals(reassessment, "reserved"))
        blockers.push_back("高スコアの自動修正・再審査が未解決です。人間の確認が必要です");
    const Json* reasons_value = js::get(&pull_request, "reasons");
    const Json* ci = js::get(&pull_request, "ci");
    std::size_t failed_tests = 0;
    if (js::is_array(ci)) {
        for (const Json& entry : *ci)
            if (js::equals(js::get(&entry, "status"), "failed")) ++failed_tests;
    }
    if (failed_tests > 0)
        blockers.push_back(js::number_to_string(static_cast<double>(failed_tests)) + " 件の登録テストが失敗しました");
    if (!js::nullish(reasons_value)) {
        if (!reasons_value->is_array()) js::throw_type_error("pullRequest.reasons is not iterable");
        for (const Json& reason : *reasons_value) blockers.push_back(reason);
    }
    const Json* question = js::get(&pull_request, "humanQuestion");
    if (js::truthy(question)) blockers.push_back(*question);
    const Json* score = js::get(&risk, "score");
    const bool finite_score = js::is_number(score) && std::isfinite(score->get<double>());
    if (!js::truthy(&risk) || !finite_score) blockers.push_back("マージリスクが未確認です");
    if (js::truthy(&risk) && js::is_number(score)
        && (score->get<double>() >= 100 || score->get<double>() > js::to_number(risk_threshold))) {
        blockers.push_back("マージリスク " + js::to_string(score) + " は自動マージ範囲外です (設定閾値 "
                           + js::to_string(risk_threshold) + "、100以上は再審査)");
    }
    if (require_runtime_clear && js::truthy(js::get(js::get(&pull_request, "runtimeVerification"), "required"))
        && !external_verification_clears(&pull_request))
        blockers.push_back("人間による動作確認が必要です");
    Json unique = Json::array();
    for (const Json& blocker : blockers) push_unique(unique, blocker);
    return unique;
}

// JS `a && b && c`: the first falsy operand, or the last one.
Json js_and(const Json* first, bool second, bool third) {
    if (!js::truthy(first)) return first ? *first : Json(nullptr);
    return second && third;
}

// String#localeCompare for the timestamps the board sorts by. ICU's root collation and code
// point order agree on ISO-8601 strings of one shape; other strings are a known difference.
int locale_compare(const std::string& left, const std::string& right) {
    return left < right ? -1 : (left > right ? 1 : 0);
}

double number_or_zero(const Json& record, const char* key) {
    static const Json zero = 0;
    return js::to_number(js::coalesce(js::get(&record, key), &zero));
}

std::string string_or_empty(const Json& record, const char* key) {
    static const Json empty = "";
    return js::to_string(js::coalesce(js::get(&record, key), &empty));
}

} // namespace

const Json& decision_states() {
    static const Json states = Json{
        {"needs_human", Json{{"order", 0}, {"label", "人間の判断が必要"}, {"tone", "bad"}}},
        {"failed", Json{{"order", 1}, {"label", "審査が失敗"}, {"tone", "bad"}}},
        {"in_review", Json{{"order", 2}, {"label", "審査中"}, {"tone", "warn"}}},
        {"auto_ok", Json{{"order", 3}, {"label", "自動マージ可"}, {"tone", "ok"}}},
        {"merged", Json{{"order", 4}, {"label", "マージ済み"}, {"tone", "idle"}}},
        {"closed", Json{{"order", 5}, {"label", "取り下げ"}, {"tone", "idle"}}},
    };
    return states;
}

Json decide_pull_request(const Json& pull_request, const Json* settings) {
    if (settings && settings->is_null()) js::throw_type_error("Cannot destructure 'settings' as it is null.");
    static const Json false_value = false;
    static const Json hundred = 100;
    static const Json true_value = true;
    const Json* enabled_value = js::get(settings, "autoMergeEnabled");
    const Json* auto_merge_enabled = enabled_value ? enabled_value : &false_value;
    const Json* threshold_value = js::get(settings, "autoMergeRiskThreshold");
    const Json* risk_threshold = threshold_value ? threshold_value : &hundred;
    const Json* runtime_value = js::get(settings, "autoMergeRequiresRuntimeVerificationClear");
    const bool require_runtime_clear = js::truthy(runtime_value ? runtime_value : &true_value);

    const Json* status = js::get(&pull_request, "status");
    const Json* check = js::get(&pull_request, "checkStatus");
    const bool settled = !js::equals(status, "merged") && !js::equals(status, "closed") && !js::equals(check, "queued")
                         && !js::equals(check, "running");
    const Json merge_risk = effective_merge_risk(&pull_request);
    const Json blockers =
        settled ? blockers_of(pull_request, risk_threshold, require_runtime_clear, merge_risk) : Json::array();
    const std::string state = classify_decision(pull_request, blockers);
    const Json* score_value = js::get(&merge_risk, "score");
    const Json score = js::nullish(score_value) ? Json(nullptr) : *score_value;
    const bool score_is_number = score.is_number();
    const Json band = score_is_number ? risk_band_of(score.get<double>()) : Json(nullptr);
    const bool human_override = is_human_overrideable_review_hold(&pull_request);
    const bool open = js::equals(status, "open");
    const bool mergeable = open && (js::equals(check, "test_ok") || human_override);

    Json out = pull_request.is_object() ? pull_request : Json::object();
    if (js::truthy(&merge_risk)) out["mergeRisk"] = merge_risk;
    const Json& entry = decision_states()[state];
    Json decision = Json::object();
    decision["state"] = state;
    decision["label"] = entry["label"];
    decision["tone"] = entry["tone"];
    decision["order"] = entry["order"];
    decision["blockers"] = blockers;
    decision["riskScore"] = score;
    decision["riskBand"] = score_is_number ? band["band"] : Json(nullptr);
    decision["riskBandLabel"] = score_is_number ? band["label"] : Json(nullptr);
    decision["riskThreshold"] = *risk_threshold;
    decision["runtimeVerificationRequired"] = [&] {
        const Json* required = js::get(js::get(&pull_request, "runtimeVerification"), "required");
        return required && *required == true;
    }();
    decision["externalVerification"] = external_verification_decision(&pull_request);
    decision["autoMergeEnabled"] = *auto_merge_enabled;
    decision["autoMergeEligible"] = js_and(auto_merge_enabled, state == "auto_ok", open);
    decision["humanDecisionMergeable"] = human_override;
    decision["humanOverrideMergeable"] = human_override;
    decision["mergeable"] = mergeable;
    out["decision"] = std::move(decision);
    return out;
}

double compare_by_board_priority(const Json& left, const Json& right) {
    const auto mergeable = [](const Json& record) {
        const Json* value = js::get(js::get_strict(&record, "decision", "decision"), "mergeable");
        return js::to_number(value);
    };
    const double by_mergeable = mergeable(right) - mergeable(left);
    if (by_mergeable != 0) return by_mergeable;  // NaN too: Array#sort reads it as equal
    const int by_created = locale_compare(string_or_empty(right, "createdAt"), string_or_empty(left, "createdAt"));
    if (by_created != 0) return by_created;
    const int by_updated = locale_compare(string_or_empty(right, "updatedAt"), string_or_empty(left, "updatedAt"));
    if (by_updated != 0) return by_updated;
    return number_or_zero(right, "number") - number_or_zero(left, "number");
}

Json decide_pull_requests(const Json& pull_requests, const Json* settings) {
    if (!pull_requests.is_array()) js::throw_type_error("pullRequests.map is not a function");
    std::vector<Json> decided;
    for (const Json& pull_request : pull_requests) decided.push_back(decide_pull_request(pull_request, settings));
    // Array#sort is stable; a NaN from the comparator counts as equal.
    std::stable_sort(decided.begin(), decided.end(), [](const Json& left, const Json& right) {
        return compare_by_board_priority(left, right) < 0;
    });
    Json out = Json::array();
    for (auto& entry : decided) out.push_back(std::move(entry));
    return out;
}

Json auto_merge_decision(const Json& pull_request, const Json* settings) {
    if (js::nullish(settings))
        js::throw_type_error(std::string("Cannot read properties of ") + (settings ? "null" : "undefined")
                             + " (reading 'autoMergeEnabled')");
    if (!js::truthy(js::get(settings, "autoMergeEnabled")))
        return Json{{"merge", false}, {"reason", "オートマージは無効です"}};
    const Json decided = decide_pull_request(pull_request, settings);
    const Json* status = js::get(&decided, "status");
    if (!js::equals(status, "open"))
        return Json{{"merge", false}, {"reason", "PR は " + js::to_string(status) + " です"}};
    const Json& decision = decided["decision"];
    if (!js::truthy(&decision["autoMergeEligible"])) {
        const Json& blockers = decision["blockers"];
        return Json{{"merge", false},
                    {"reason", !blockers.empty() ? js::join(blockers, " / ")
                                                 : "状態 " + decision["label"].get<std::string>() + " はオートマージ対象外です"}};
    }
    return Json{{"merge", true},
                {"reason", "マージリスク " + js::to_string(&decision["riskScore"]) + " が閾値 "
                               + js::to_string(&decision["riskThreshold"]) + " 以下です"}};
}

Json auto_merge_record(const Json* merged, const Json* reason, const std::string& at) {
    Json out = Json::object();
    out["attempted"] = true;
    if (merged) out["merged"] = *merged;
    if (reason) out["reason"] = *reason;
    out["at"] = at;
    return out;
}

} // namespace revisor::logic
