// Domain: pr-notification
#include "worker/risk_notice.hpp"

#include "common/js_json.hpp"
#include "common/js_ops.hpp"
#include "common/js_regex.hpp"
#include "common/js_value.hpp"
#include "lapilli/json.hpp"
#include "logic/merge_risk.hpp"
#include "worker/pr_lifecycle_notice.hpp"
#include "worker/reporter_values.hpp"

#include <cmath>

namespace revisor::worker {

using namespace reporter_values;

std::string risk_notice_text(const Json* event, const Json* pull_request) {
    const Json risk = logic::effective_merge_risk(pull_request);
    const Json* score = member(ptr(risk), "score");
    const bool merged = js::equals(event, "merged");
    const std::string label = merged ? "60以上のスコアでマージしました" : "自動修正・再審査で解決しないため人間の確認が必要です";
    Json report;
    if (merged) {
        report = pull_request == nullptr ? Json(Json::value_t::discarded) : *pull_request;
    } else {
        report = js::spread_copy(pull_request == nullptr ? Json() : *pull_request);
        Json reasons = Json::array();
        const Json* existing = member(pull_request, "reasons");
        if (!js::nullish(existing)) {
            if (!existing->is_array()) js::throw_type_error("pr.reasons is not iterable");
            for (const Json& reason : *existing) reasons.push_back(reason);
        }
        const Json* factors = member(member(pull_request, "mergeRisk"), "factors");
        if (!js::nullish(factors)) {
            if (!factors->is_array()) js::throw_type_error("(pr.mergeRisk?.factors ?? []).slice is not a function");
            std::size_t taken = 0;
            for (const Json& factor : *factors) {
                if (taken++ >= 3) break;
                if (js::nullish(&factor)) js::throw_type_error("Cannot read properties of " + std::string(factor.is_null() ? "null" : "undefined") + " (reading 'detail')");
                const Json* text = js::coalesce(member(&factor, "detail"), member(&factor, "code"));
                reasons.push_back(js::nullish(text) ? std::string() : js::to_string(text));
            }
        }
        const Json* failure = member(member(pull_request, "riskReassessment"), "failure");
        if (js::truthy(failure)) reasons.push_back(*failure);
        report["reasons"] = reasons;
    }
    const std::string score_text =
        score != nullptr && score->is_number() && std::isfinite(score->get<double>()) ? js::to_string(score) : "未確認";
    const Json lifecycle_event = merged ? "merged" : "review_failed";
    const Json* head = js::coalesce(member(pull_request, "reviewedHeadSha"), member(pull_request, "headSha"));
    const Json head_value = js::nullish(head) ? Json("未確認") : *head;
    static const js::JsRegex non_hex("[^a-fA-F0-9]", "g");
    const std::string head_text =
        js::slice_units(js::replace(non_hex, js::to_string(&head_value), [](const js::RegexMatch&) { return std::string(); }), 40);
    return label + "\nマージリスク: " + score_text + "\n" + pull_request_lifecycle_message(&lifecycle_event, ptr(report))
        + "\nRv local PR: " + js::to_string(member(pull_request, "number")) + "\n対象head: " + head_text;
}

std::string notify_risk_system(const Json* base_url, const Json* event, const Json* pull_request,
                               const RiskTransport& transport) {
    if (!js::truthy(base_url)) return "unavailable";
    try {
        std::string base = js::to_string(base_url);
        if (!base.empty() && base.back() == '/') base.pop_back();
        Json body = Json::object();
        body["channel"] = "system";
        body["session_id"] = nullptr;
        body["author_label"] = "Revisor";
        Json metadata = Json::object();
        metadata["source"] = "revisor-risk-notice";
        put(metadata, "local_pr_id", member(pull_request, "id"));
        body["metadata"] = metadata;
        body["text"] = js::slice_units(risk_notice_text(event, pull_request), 2000);
        body["mention_admin"] = true;
        const std::optional<HttpAnswer> answer = transport(base + "/v1/chat", lapilli::json::stringify(body));
        if (!answer) return "unknown";
        if (answer->status < 200 || answer->status > 299) return "rejected";
        const Json result = js::parse_json(answer->body);
        if (result.is_null()) js::get_strict(&result, "mention_admin_resolved", "result");
        const Json* resolved = member(&result, "mention_admin_resolved");
        return resolved != nullptr && resolved->is_boolean() && resolved->get<bool>() ? "accepted" : "mention_unconfirmed";
    } catch (...) {
        return "unknown";
    }
}

} // namespace revisor::worker
