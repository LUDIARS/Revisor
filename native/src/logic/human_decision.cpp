// Domain: local-pr-lifecycle
#include "logic/human_decision.hpp"

#include "common/js_ops.hpp"
#include "common/js_regex.hpp"
#include "common/js_string.hpp"

#include <array>

namespace revisor::logic {
namespace {

using lapilli::Json;
using js::JsRegex;

const std::array<JsRegex, 3>& system_review_reason_patterns() {
    static const std::array<JsRegex, 3> patterns{
        JsRegex("^レビュアーが安全なドメイン／仕様定義に必要な情報が不足していると報告しました$"),
        JsRegex("^セキュリティスキャンが完了しませんでした:"),
        JsRegex("^セキュリティスキャンの結果を利用できません$"),
    };
    return patterns;
}

const JsRegex& merge_conflict_reason_pattern() {
    static const JsRegex pattern(
        "^The head conflicts with the current '.+'; rebase the branch and submit a new review\\.$");
    return pattern;
}

const JsRegex& pre_merge_system_failure_pattern() {
    static const JsRegex pattern("pre-merge security scan (?:did not complete|produced no usable result)", "i");
    return pattern;
}

const JsRegex& hard_failure_pattern() {
    static const JsRegex pattern("information leakage|registered test|security finding\\(s\\)|actual finding", "i");
    return pattern;
}

const JsRegex& system_failure_pattern() {
    static const JsRegex pattern(
        "Anatomia|review investigation failed|reviewer failed|security scan|ENOENT|spawn|timed? out|unavailable|"
        "not configured|is not a function|could not (?:start|read|resolve|load)",
        "i");
    return pattern;
}

bool is_system_review_reason(const Json& reason) {
    const std::string text = js::to_string(&reason);
    for (const JsRegex& pattern : system_review_reason_patterns())
        if (pattern.test(text)) return true;
    return false;
}

bool is_human_attention_reason(const Json& reason) {
    return js::equals(&reason, kGeniusHumanDecisionReason) || js::equals(&reason, "対象ドメインが未設定です")
           || merge_conflict_reason_pattern().test(js::to_string(&reason)) || is_system_review_reason(reason);
}

const Json& reasons_of(const Json* pull_request) {
    static const Json empty = Json::array();
    const Json* reasons = js::get(pull_request, "reasons");
    return js::is_array(reasons) ? *reasons : empty;
}

std::string trimmed_error(const Json* pull_request) {
    const Json* error = js::get(pull_request, "error");
    return js::is_string(error) ? js::trim(error->get<std::string>()) : std::string();
}

} // namespace

bool has_concrete_review_failure(const Json* pull_request) {
    if (!js::equals(js::get(pull_request, "checkStatus"), "action_required")) return false;
    const Json* ci = js::get(pull_request, "ci");
    if (js::is_array(ci)) {
        for (const Json& entry : *ci)
            if (js::equals(js::get(&entry, "status"), "failed")) return true;
    }
    const std::string error = trimmed_error(pull_request);
    if (!error.empty() && hard_failure_pattern().test(error)) return true;
    for (const Json& reason : reasons_of(pull_request))
        if (!is_human_attention_reason(reason)) return true;
    return false;
}

bool is_sole_genius_human_decision_hold(const Json* pull_request) {
    const Json& reasons = reasons_of(pull_request);
    const Json* cards = js::get(js::get(pull_request, "geniusGuidance"), "cards");
    return js::equals(js::get(pull_request, "status"), "open")
           && js::equals(js::get(pull_request, "checkStatus"), "action_required")
           && js::equals(js::get(pull_request, "reviewer"), "genius") && reasons.size() == 1
           && js::equals(&reasons[0], kGeniusHumanDecisionReason) && js::is_array(cards) && !cards->empty();
}

bool is_human_overrideable_review_hold(const Json* pull_request) {
    if (is_sole_genius_human_decision_hold(pull_request)) return true;
    if (!js::equals(js::get(pull_request, "status"), "open")) return false;
    const Json& reasons = reasons_of(pull_request);
    const auto all_system = [&] {
        for (const Json& reason : reasons)
            if (!is_system_review_reason(reason)) return false;
        return true;
    };
    const Json* check = js::get(pull_request, "checkStatus");
    if (js::equals(check, "failed")) {
        const std::string error = trimmed_error(pull_request);
        return !error.empty() && !hard_failure_pattern().test(error) && system_failure_pattern().test(error)
               && all_system();
    }
    if (!js::equals(check, "action_required")) return false;
    return !reasons.empty() && all_system();
}

bool can_bypass_pre_merge_system_failure(const Json* pull_request) {
    const Json* merge_error = js::get(pull_request, "mergeError");
    return js::equals(js::get(pull_request, "status"), "open") && js::is_string(merge_error)
           && pre_merge_system_failure_pattern().test(merge_error->get<std::string>());
}

Json approved_pull_request_for_manual_merge(const Json* pull_request) {
    if (!is_human_overrideable_review_hold(pull_request)) return pull_request ? *pull_request : Json(nullptr);
    // A hold is only ever found on an object, so the spread below copies its keys in order.
    Json out = *pull_request;
    out["checkStatus"] = "test_ok";
    out["reasons"] = Json::array();
    out["error"] = nullptr;
    out["humanQuestion"] = nullptr;
    const Json* reviewed = js::coalesce(js::get(pull_request, "reviewedHeadSha"), js::get(pull_request, "headSha"));
    if (reviewed) out["reviewedHeadSha"] = *reviewed;
    else out.erase("reviewedHeadSha");
    return out;
}

} // namespace revisor::logic
