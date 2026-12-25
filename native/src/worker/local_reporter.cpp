// Domain: pr-notification
#include "worker/local_reporter.hpp"

#include "cli/file_lock.hpp"
#include "common/js_date.hpp"
#include "common/js_json.hpp"
#include "common/js_ops.hpp"
#include "common/js_regex.hpp"
#include "common/js_string.hpp"
#include "common/js_value.hpp"
#include "lapilli/json.hpp"
#include "logic/leakage.hpp"
#include "logic/merge_risk.hpp"
#include "logic/risk_reassessment.hpp"
#include "worker/review_flow.hpp"
#include "worker/review_tools.hpp"

#include <cmath>
#include <iostream>
#include <set>
#include <stdexcept>
#include <vector>

namespace revisor::worker {

namespace {

const Json* member(const Json* object, std::string_view key) { return js::get(object, key); }

/** obj[key] = value unless value is undefined (a missing key stays missing, as JSON drops it). */
void put(Json& object, const std::string& key, const Json* value) {
    if (value == nullptr) {
        js::erase_key(object, key);
        return;
    }
    object[key] = *value;
}

/** `value ?? fallback`. */
Json value_or(const Json* value, Json fallback) { return js::nullish(value) ? std::move(fallback) : *value; }

const Json* ptr(const Json& value) { return value.is_discarded() ? nullptr : &value; }

std::string lower_string(const Json* value) { return js::to_lower_case(js::to_string(value)); }

bool test(const js::JsRegex& regex, const Json* value) { return regex.test(js::to_string(value)); }

std::vector<Json> array_items(const Json* value) {
    std::vector<Json> out;
    if (value != nullptr && value->is_array())
        for (const Json& item : *value) out.push_back(item);
    return out;
}

bool contains(const std::vector<std::string>& values, const std::string& value) {
    for (const std::string& item : values)
        if (item == value) return true;
    return false;
}

// ---- pr-lifecycle-notice ----

const std::string kZeroWidthSpace = "\xE2\x80\x8B";

std::string plain(const Json* value) {
    const std::string text = js::nullish(value) ? std::string() : js::to_string(value);
    static const js::JsRegex spaces(R"(\s+)", "g");
    static const js::JsRegex mentions("@(everyone|here)", "gi");
    static const js::JsRegex user_mention("<@", "g");
    std::string out = js::replace(spaces, logic::redact_secret_lines(text), [](const js::RegexMatch&) { return std::string(" "); });
    out = js::trim(out);
    out = js::replace(mentions, out, [](const js::RegexMatch& match) { return "@" + kZeroWidthSpace + *match.groups[1]; });
    return js::replace(user_mention, out, [](const js::RegexMatch&) { return "<" + kZeroWidthSpace + "@"; });
}

std::string pull_request_label(const Json* pull_request) {
    return plain(member(pull_request, "repository")) + "#" + plain(member(pull_request, "number"));
}

std::optional<std::string> title_line(const Json* pull_request) {
    const std::string title = plain(member(pull_request, "title"));
    if (title.empty()) return std::nullopt;
    return "「" + js::slice_units(title, 200) + "」";
}

std::string without_local_paths(const std::string& value) {
    // The Node source looks behind for `^|[\s"'(=]`, two lengths that Boost cannot look behind; "not
    // preceded by anything outside the set" is the same condition at a fixed length of one.
    static const js::JsRegex absolute_path(
        R"re((?:(?<![A-Za-z0-9])[A-Za-z]:[\\/]|(?<![^\s"'(=])\/)(?:[^\s"'(),;]*[\\/])+([^\s"'(),;]*))re", "g");
    return js::replace(absolute_path, value, [](const js::RegexMatch& match) {
        return "…/" + match.groups[1].value_or("undefined");
    });
}

std::string reason_text(const Json* value) {
    static const js::JsRegex private_endpoint(
        R"re(\bhttps?:\/\/(?:localhost|127(?:\.\d{1,3}){3}|10(?:\.\d{1,3}){3}|192\.168(?:\.\d{1,3}){2}|172\.(?:1[6-9]|2\d|3[01])(?:\.\d{1,3}){2}|\[::1\]|[^\s/:]+\.local)(?::\d+)?(?=\/|\s|$)(?:\/[^\s]*)?)re",
        "gi");
    const std::string text = js::nullish(value) ? std::string() : js::to_string(value);
    const std::string without_endpoints =
        js::replace(private_endpoint, text, [](const js::RegexMatch&) { return std::string("[redacted: private endpoint]"); });
    const Json stripped = without_local_paths(without_endpoints);
    return plain(&stripped);
}

std::vector<std::string> summarize_reasons(const Json* pull_request) {
    std::vector<std::string> reasons;
    if (js::equals(member(pull_request, "checkStatus"), "failed") && js::truthy(member(pull_request, "error"))) {
        reasons.push_back(reason_text(member(pull_request, "error")));
    } else {
        const Json* list = member(pull_request, "reasons");
        if (!js::nullish(list)) {
            if (!list->is_array()) js::throw_type_error("(pullRequest.reasons ?? []).map is not a function");
            for (const Json& reason : *list) reasons.push_back(reason_text(&reason));
        }
    }
    std::vector<std::string> listed;
    for (std::size_t i = 0; i < reasons.size() && i < 5; ++i) listed.push_back("- " + js::slice_units(reasons[i], 300));
    if (reasons.size() > 5) listed.push_back("- ほか " + std::to_string(reasons.size() - 5) + " 件");
    return listed;
}

} // namespace

std::string pull_request_lifecycle_message(const Json* event, const Json* pull_request) {
    if (js::nullish(pull_request)) js::get_strict(pull_request, "repository", "pullRequest");
    const std::string label = pull_request_label(pull_request);
    const std::optional<std::string> title = title_line(pull_request);
    std::vector<std::string> lines;
    auto push_title = [&] {
        if (title) lines.push_back(*title);
    };
    auto refs = [&] {
        return plain(member(pull_request, "headRef")) + " → " + plain(member(pull_request, "baseRef"));
    };
    if (js::equals(event, "created")) {
        lines.push_back("🆕 Revisor PR 発行: " + label);
        push_title();
        lines.push_back(refs());
        lines.push_back("レビューを受け付けました。");
    } else if (js::equals(event, "review_passed")) {
        lines.push_back("✅ Revisor 審査通過: " + label);
        push_title();
        lines.push_back("Open / Test OK です。");
        lines.push_back("テスト開始OK / マージOKです。");
    } else if (js::equals(event, "review_queued")) {
        lines.push_back("🔁 Revisor 再審査: " + label);
        push_title();
        lines.push_back("レビューを再キューしました。");
    } else if (js::equals(event, "review_failed")) {
        lines.push_back("❌ Revisor 審査失敗: " + label);
        push_title();
        const std::vector<std::string> reasons = summarize_reasons(pull_request);
        if (!reasons.empty()) {
            lines.push_back("理由:");
            lines.insert(lines.end(), reasons.begin(), reasons.end());
        }
    } else if (js::equals(event, "merged")) {
        lines.push_back("🟣 Revisor PR マージ: " + label);
        push_title();
        if (js::truthy(member(pull_request, "mergeCommitSha")))
            lines.push_back("マージコミット: " + js::slice_units(plain(member(pull_request, "mergeCommitSha")), 12));
        if (js::truthy(member(pull_request, "releaseTag")))
            lines.push_back("リリース: " + plain(member(pull_request, "releaseTag")));
        if (js::truthy(member(pull_request, "releaseUrl"))) lines.push_back(plain(member(pull_request, "releaseUrl")));
    } else if (js::equals(event, "closed")) {
        lines.push_back("🗑️ Revisor PR 取り下げ: " + label);
        push_title();
        lines.push_back(refs());
        const std::string reason = reason_text(member(pull_request, "closeReason"));
        lines.push_back(!reason.empty() ? "理由: " + js::slice_units(reason, 300) : std::string("理由の記録はありません。"));
        lines.push_back("マージされていません。ブランチは残っています。");
    } else if (js::equals(event, "bypass_merged")) {
        lines.push_back("⚠️ Revisor バイパスマージ: " + label);
        push_title();
        if (js::truthy(member(pull_request, "mergeCommitSha")))
            lines.push_back("マージコミット: " + js::slice_units(plain(member(pull_request, "mergeCommitSha")), 12));
        const Json* reason = member(member(pull_request, "bypassMerge"), "reason");
        if (js::truthy(reason)) lines.push_back("理由: " + plain(reason));
        lines.push_back("審査を通していません。復旧後に後追いレビューが必要です。");
    } else {
        js::throw_type_error("Unknown PR lifecycle event '" + js::to_string(event) + "'.");
    }
    std::string out;
    for (std::size_t i = 0; i < lines.size(); ++i) {
        if (i > 0) out += "\n";
        out += lines[i];
    }
    return out;
}

std::string pull_request_lifecycle_tone(const Json* event) {
    if (js::equals(event, "review_passed")) return "ok";
    if (js::equals(event, "review_failed")) return "bad";
    if (js::equals(event, "merged")) return "merged";
    if (js::equals(event, "bypass_merged")) return "warn";
    if (js::equals(event, "review_queued")) return "warn";
    if (js::equals(event, "closed")) return "warn";
    return "idle";
}

// ---- retry-review ----

Json failed_verification_targets(const Json* pull_request) {
    std::vector<std::string> targets;
    auto add = [&](const std::string& target) {
        if (!contains(targets, target)) targets.push_back(target);
    };
    static const js::JsRegex tests_reason("登録テスト");
    static const js::JsRegex leakage_reason("情報流出");
    static const js::JsRegex anatomia_reason("対象ドメイン|Anatomia|アーキテクチャ|複雑度");
    static const js::JsRegex security_reason("セキュリティスキャン|セキュリティ所見");
    for (const Json& reason : array_items(member(pull_request, "reasons"))) {
        if (test(tests_reason, &reason)) add("tests");
        if (test(leakage_reason, &reason)) add("leakage");
        if (test(anatomia_reason, &reason)) add("anatomia");
        if (test(security_reason, &reason)) add("security");
    }
    const Json* error_value = member(pull_request, "error");
    const Json error = js::nullish(error_value) ? Json("") : Json(js::to_string(error_value));
    static const js::JsRegex tests_error("test|npm|pnpm|vitest", "i");
    static const js::JsRegex anatomia_error("Anatomia", "i");
    static const js::JsRegex security_error("security|codex-security", "i");
    static const js::JsRegex leak_error("leak", "i");
    if (test(tests_error, &error)) add("tests");
    if (test(anatomia_error, &error)) add("anatomia");
    if (test(security_error, &error)) add("security");
    if (test(leak_error, &error)) add("leakage");
    const bool security_skipped = js::equals(member(member(pull_request, "security"), "status"), "skipped");
    if (contains(targets, "tests") && security_skipped) add("security");
    if (contains(targets, "leakage") && security_skipped) add("security");
    Json out = Json::array();
    for (const std::string& target : targets) out.push_back(target);
    return out;
}

bool conflict_resolution_after_review(const Json* pull_request) {
    const Json* record = member(pull_request, "mergeConflictAfterReview");
    if (!js::truthy(record) || !js::is_string(member(record, "reviewedHeadSha"))) return false;
    const Json* reviewed = member(pull_request, "reviewedHeadSha");
    return js::is_string(reviewed)
        && js::to_lower_case(member(record, "reviewedHeadSha")->get<std::string>())
               == js::to_lower_case(reviewed->get<std::string>());
}

Json retry_review_scope(const Json* pull_request, const Json* current_head_sha, const Json* options) {
    static const js::JsRegex review_reason("レビュアーが|Genius 判断", "i");
    static const js::JsRegex review_error("(?:opposite-model|reviewer) review(?:er)? failed", "i");
    const std::vector<Json> reasons = array_items(member(pull_request, "reasons"));
    const bool resolved_conflict = conflict_resolution_after_review(pull_request);
    const Json* unchanged_flag = member(options, "reviewedContentUnchanged");
    const bool content_unchanged =
        unchanged_flag != nullptr && unchanged_flag->is_boolean() && unchanged_flag->get<bool>();
    auto completed_for = [&](bool unchanged) {
        Json query = Json::object();
        put(query, "headSha", current_head_sha);
        query["contentUnchanged"] = unchanged;
        std::vector<std::string> stages;
        for (const Json& stage : completed_stages_for_head(pull_request, &query)) stages.push_back(stage.get<std::string>());
        return stages;
    };
    const std::vector<std::string> completed = completed_for(content_unchanged);
    bool review_rejected = false;
    for (const Json& reason : reasons)
        if (test(review_reason, &reason)) review_rejected = true;
    const Json* error_value = member(pull_request, "error");
    const Json error = js::nullish(error_value) ? Json("") : Json(js::to_string(error_value));
    if (test(review_error, &error)) review_rejected = true;
    const bool review_reusable = contains(completed, "review") || (resolved_conflict && contains(completed_for(true), "review"));
    if (!review_reusable || review_rejected) {
        Json out = Json::object();
        out["reviewMode"] = "full";
        out["verificationTargets"] = Json::array();
        return out;
    }
    const Json failed = failed_verification_targets(pull_request);
    auto failed_has = [&](const std::string& stage) {
        for (const Json& item : failed)
            if (item == stage) return true;
        return false;
    };
    const bool previous_plan_advised = js::equals(member(member(pull_request, "reviewPlan"), "source"), "advised");
    std::vector<std::string> rerun = {"leakage"};
    for (const Json& stage_json : deterministic_review_stages()) {
        const std::string stage = stage_json.get<std::string>();
        if (previous_plan_advised || resolved_conflict || failed_has(stage) || !contains(completed, stage)) {
            if (!contains(rerun, stage)) rerun.push_back(stage);
        }
    }
    std::vector<std::string> reused;
    for (const std::string& stage : completed)
        if (!contains(rerun, stage)) reused.push_back(stage);
    if (review_reusable && !contains(rerun, "review") && !contains(reused, "review")) reused.push_back("review");
    Json reused_stages = Json::array();
    for (const Json& stage : review_progress_stages())
        if (contains(reused, stage.get<std::string>())) reused_stages.push_back(stage);
    const Json reviewed_head_sha = reviewed_head_sha_of(pull_request);
    Json targets = Json::array();
    for (const char* target : {"leakage", "tests", "anatomia", "security"})
        if (contains(rerun, target)) targets.push_back(target);
    Json out = Json::object();
    out["reviewMode"] = "verification";
    out["verificationTargets"] = targets;
    out["reusedStages"] = reused_stages;
    Json reused_review = Json::object();
    reused_review["reviewedHeadSha"] = reviewed_head_sha;
    reused_review["currentHeadSha"] = js::to_string(current_head_sha);
    const bool same_head = js::truthy(&reviewed_head_sha)
        && js::to_lower_case(js::to_string(&reviewed_head_sha)) == lower_string(current_head_sha);
    reused_review["matchedBy"] = same_head ? "head_sha" : content_unchanged ? "diff_content" : "merge_conflict_resolution";
    out["reusedReview"] = reused_review;
    return out;
}

// ---- risk-notice ----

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

// ---- risk-reassessment ----

void notify_risk_once(const ReporterStore& store, const Json& id, const std::string& event, const RiskNotify& notify,
                      const Clock& now) {
    bool claimed = false;
    const Json reserved = store.update_pull_request_with(id, [&](const Json& pr) {
        const Json* notices = member(&pr, "riskNotices");
        if (js::truthy(member(notices, event))) return Json::object();
        claimed = true;
        Json next = js::spread_copy(notices == nullptr ? Json() : *notices);
        Json entry = Json::object();
        entry["status"] = "unknown";
        entry["at"] = now();
        next[event] = entry;
        Json patch = Json::object();
        patch["riskNotices"] = next;
        return patch;
    });
    if (!claimed) return;
    std::string status = "unavailable";
    try {
        status = notify ? notify(event, reserved) : "unavailable";
    } catch (...) {
        status = "unknown";
    }
    store.update_pull_request_with(id, [&](const Json& pr) {
        const Json* notices = member(&pr, "riskNotices");
        Json next = js::spread_copy(notices == nullptr ? Json() : *notices);
        Json entry = Json::object();
        entry["status"] = status;
        entry["at"] = now();
        next[event] = entry;
        Json patch = Json::object();
        patch["riskNotices"] = next;
        return patch;
    });
}

namespace {

bool perform_risk_reassessment(const ReporterStore& store, const Json& id, const Json* enabled,
                               const std::function<void(const Json&)>& requeue, const RiskNotify& notify,
                               const Clock& now) {
    bool claimed = false;
    const Json pr = store.get_pull_request(id);
    const std::string action = logic::risk_reassessment_action(&pr, enabled);
    if (action == "none" || action == "clear") return false;
    if (action == "retry") {
        const Json reserved = store.update_pull_request_with(id, [&](const Json& current) {
            if (logic::risk_reassessment_action(&current, enabled) != "retry") return Json::object();
            claimed = true;
            const Json risk = logic::effective_merge_risk(&current);
            Json cycle = Json::object();
            cycle["state"] = "reserved";
            put(cycle, "originHeadSha", js::coalesce(member(&current, "reviewedHeadSha"), member(&current, "headSha")));
            cycle["originJobId"] = value_or(member(&current, "jobId"), nullptr);
            cycle["startedAt"] = now();
            cycle["attempts"] = 1;
            put(cycle, "initialScore", member(ptr(risk), "score"));
            cycle["factors"] = value_or(member(ptr(risk), "factors"), Json::array());
            cycle["reasons"] = value_or(member(&current, "reasons"), Json::array());
            Json patch = Json::object();
            patch["riskReassessment"] = cycle;
            return patch;
        });
        if (!claimed) return true;
        try {
            requeue(reserved);
            return true;
        } catch (...) {
            store.update_pull_request_with(id, [&](const Json& current) {
                const Json* cycle = member(&current, "riskReassessment");
                Json next = js::spread_copy(cycle == nullptr ? Json() : *cycle);
                next["state"] = "failed";
                next["failure"] =
                    "Automatic repair/review could not be queued; inspect the review record before retrying.";
                Json patch = Json::object();
                patch["riskReassessment"] = next;
                return patch;
            });
        }
    }
    const Json held = store.update_pull_request_with(id, [&](const Json& current) {
        const Json* status = member(&current, "checkStatus");
        if (js::equals(status, "queued") || js::equals(status, "running") || !js::equals(member(&current, "status"), "open"))
            return Json::object();
        const Json* cycle = member(&current, "riskReassessment");
        Json next = js::spread_copy(cycle == nullptr ? Json() : *cycle);
        next["state"] = "held";
        next["completedAt"] = now();
        Json patch = Json::object();
        patch["riskReassessment"] = next;
        return patch;
    });
    if (js::equals(member(member(&held, "riskReassessment"), "state"), "held"))
        notify_risk_once(store, id, "needs_human", notify, now);
    return true;
}

} // namespace

bool handle_risk_reassessment(const ReporterStore& store, const Json& id, const Json* enabled,
                              const std::function<void(const Json&)>& requeue, const RiskNotify& notify,
                              const Clock& now) {
    if (store.path.empty()) return perform_risk_reassessment(store, id, enabled, requeue, notify, now);
    bool result = false;
    cli::with_file_lock(store.path + ".lifecycle",
                        [&] { result = perform_risk_reassessment(store, id, enabled, requeue, notify, now); },
                        "risk-reassessment");
    return result;
}

// ---- local-reporter ----

namespace {

Json analysis_projection(const Json* result) {
    const Json* analysis = member(result, "analysis");
    if (!js::truthy(analysis)) return nullptr;
    Json out = Json::object();
    put(out, "domain", member(analysis, "domain"));
    put(out, "quality", member(analysis, "quality"));
    put(out, "architecture", member(analysis, "architecture"));
    put(out, "baselineComplexityScore", member(result, "baselineComplexityScore"));
    put(out, "baselineComplexityFunctionCount", member(result, "baselineComplexityFunctionCount"));
    put(out, "complexityScoreDelta", member(result, "complexityScoreDelta"));
    out["baselineFunctionComplexity"] = value_or(member(result, "baselineFunctionComplexity"), nullptr);
    out["complexityComparison"] = value_or(member(result, "complexityComparison"), nullptr);
    put(out, "source", member(result, "analysisSource"));
    return out;
}

Json anatomia_gate_projection(const Json* result) {
    const Json* gate = member(result, "anatomiaGate");
    if (!js::truthy(gate)) return nullptr;
    Json out = Json::object();
    put(out, "status", member(gate, "status"));
    put(out, "message", member(gate, "message"));
    const Json* reasons = member(gate, "reasons");
    out["reasons"] = js::is_array(reasons) ? *reasons : Json::array();
    const Json* advisories = member(gate, "advisories");
    out["advisories"] = js::is_array(advisories) ? *advisories : Json::array();
    return out;
}

std::string anatomia_gate_tone(const Json* status) {
    if (js::equals(status, "blocked")) return "error";
    if (js::equals(status, "passed")) return "ok";
    return "idle";
}

Json stage_outcome_projection(const Json* stage, const Json* payload) {
    Json out = Json::object();
    if (js::equals(stage, "anatomia")) {
        out["anatomia"] = analysis_projection(payload);
    } else if (js::equals(stage, "tests")) {
        out["ci"] = value_or(member(payload, "ci"), Json::array());
    } else if (js::equals(stage, "security")) {
        out["security"] = value_or(member(payload, "security"), nullptr);
    } else {
        out["reviewer"] = value_or(member(payload, "reviewer"), nullptr);
        out["reviewPlan"] = value_or(member(payload, "plan"), nullptr);
        out["reviewerOutput"] = value_or(member(payload, "reviewerOutput"), nullptr);
        out["antipatterns"] = value_or(member(payload, "antipatterns"), nullptr);
    }
    return out;
}

std::vector<Json> planned_review_stages(const Json& job) {
    const Json* request = member(&job, "request");
    std::vector<Json> stages;
    auto add = [&](const Json& stage) {
        for (const Json& existing : stages)
            if (js::strict_equals(&existing, &stage)) return;
        stages.push_back(stage);
    };
    const Json* targets = member(request, "verificationTargets");
    if (js::nullish(targets)) {
        for (const char* stage : {"anatomia", "tests", "security"}) add(Json(stage));
    } else {
        if (!targets->is_array() && !targets->is_string()) js::throw_type_error("job.request.verificationTargets is not iterable");
        if (targets->is_string()) {
            const std::string text = targets->get<std::string>();
            for (std::size_t i = 0; i < text.size();) {
                const unsigned char lead = static_cast<unsigned char>(text[i]);
                const std::size_t width = lead < 0x80 ? 1 : lead < 0xE0 ? 2 : lead < 0xF0 ? 3 : 4;
                add(Json(text.substr(i, width)));
                i += width;
            }
        } else {
            for (const Json& stage : *targets) add(stage);
        }
    }
    if (js::equals(member(request, "reviewMode"), "full")) add(Json("review"));
    return stages;
}

bool has_entry(const Json* report, const std::string& id) {
    for (const Json& entry : array_items(member(report, "entries")))
        if (js::equals(member(&entry, "id"), id)) return true;
    return false;
}

Json attempt_options(const Json* attempt_id, const Json* head_sha) {
    Json options = Json::object();
    put(options, "attemptId", attempt_id);
    put(options, "headSha", head_sha);
    return options;
}

Json finish_unrun_stages(const Json* report, const Json& job, const std::string& reason, const std::string& at) {
    Json next = report == nullptr ? Json(Json::value_t::discarded) : *report;
    const Json* request = member(&job, "request");
    for (const Json& stage : planned_review_stages(job)) {
        const std::string name = js::to_string(&stage);
        const std::string result_id = "stage:" + name + ":result";
        if (has_entry(ptr(next), result_id)) continue;
        const bool started = has_entry(ptr(next), "stage:" + name + ":start");
        Json entry = Json::object();
        entry["id"] = result_id;
        entry["kind"] = "check";
        entry["label"] = name + " check";
        entry["status"] = started ? "interrupted" : "skipped";
        entry["at"] = at;
        entry["content"] = started ? std::string("The stage started, but no completed checkpoint was recorded before the review ended.")
                                   : reason;
        const Json options = attempt_options(member(&job, "id"), member(request, "headSha"));
        next = update_review_report(ptr(next), &entry, &options);
    }
    for (const Json& entry : array_items(member(report, "entries"))) {
        const std::string id = js::to_string(member(&entry, "id"));
        if (id.rfind("ci:", 0) != 0 || id.size() < 6 || id.compare(id.size() - 6, 6, ":start") != 0) continue;
        const std::string result_id = id.substr(0, id.size() - 6) + ":result";
        if (has_entry(ptr(next), result_id)) continue;
        Json item = Json::object();
        item["id"] = result_id;
        item["kind"] = "check";
        put(item, "label", member(&entry, "label"));
        item["status"] = "interrupted";
        item["at"] = at;
        item["content"] = "The registered check started, but no result was recorded before the review ended.";
        next = update_review_report(ptr(next), &item, nullptr);
    }
    return next;
}

std::string checkpoint_status(const Json* stage, const Json* payload) {
    if (js::equals(stage, "security")) {
        const Json* status = member(member(payload, "security"), "status");
        return js::nullish(status) ? "unknown" : js::to_string(status);
    }
    return "passed";
}

bool is_review_stage(const Json* stage) {
    for (const Json& known : review_progress_stages())
        if (js::strict_equals(&known, stage)) return true;
    return false;
}

bool same_head(const Json* left, const Json* right) { return lower_string(left) == lower_string(right); }

} // namespace

Json pending_review_projection() {
    Json out = Json::object();
    out["reviewedHeadSha"] = nullptr;
    out["reviewer"] = nullptr;
    out["reviewStages"] = nullptr;
    out["reusedStages"] = Json::array();
    out["mergeConflictAfterReview"] = nullptr;
    out["ci"] = Json::array();
    out["anatomia"] = nullptr;
    out["anatomiaGate"] = nullptr;
    out["leakage"] = nullptr;
    out["security"] = nullptr;
    out["reasons"] = Json::array();
    out["advisories"] = Json::array();
    out["humanQuestion"] = nullptr;
    out["reviewPlan"] = nullptr;
    out["reviewerOutput"] = nullptr;
    out["antipatterns"] = nullptr;
    out["mergeRisk"] = nullptr;
    out["runtimeVerification"] = nullptr;
    out["geniusGuidance"] = nullptr;
    out["autoMerge"] = nullptr;
    return out;
}

LocalPrReporter::LocalPrReporter(ReporterStore store, ReporterOptions options)
    : store_(std::move(store)), options_(std::move(options)) {
    if (!store_.update_pull_request || !store_.get_pull_request)
        js::throw_type_error("Local PR reporter requires a readable and writable state store.");
    if (!options_.now) options_.now = js::iso_now;
}

std::string LocalPrReporter::now() const { return options_.now(); }

bool LocalPrReporter::is_current(const Json& job) const {
    const Json* request = member(&job, "request");
    const Json pull_request = store_.get_pull_request(value_or(member(request, "localPrId"), Json()));
    if (!js::truthy(&pull_request)) return false;
    if (!js::strict_equals(member(&pull_request, "jobId"), member(&job, "id"))) return false;
    return same_head(member(&pull_request, "headSha"), member(request, "headSha"));
}

void LocalPrReporter::announce(const Json& local_pr_id) const {
    if (!options_.notify_completion) return;
    try {
        const Json pull_request = store_.get_pull_request(local_pr_id);
        if (js::truthy(&pull_request)) options_.notify_completion(pull_request);
    } catch (...) {
    }
}

void LocalPrReporter::announce_review_status(const std::string& event, const Json& local_pr_id) const {
    const Json pull_request = store_.get_pull_request(local_pr_id);
    const Json event_json = event;
    if (js::truthy(&pull_request) && store_.append_pull_request_event) {
        Json entry = Json::object();
        entry["event"] = event;
        entry["message"] = pull_request_lifecycle_message(&event_json, &pull_request);
        entry["tone"] = pull_request_lifecycle_tone(&event_json);
        store_.append_pull_request_event(local_pr_id, entry);
    }
    if (!options_.notify_review_status) return;
    try {
        if (js::truthy(&pull_request)) options_.notify_review_status(event, pull_request);
    } catch (...) {
    }
}

namespace {

constexpr std::size_t kMaxReasons = 20;
constexpr std::size_t kMaxReasonUnits = 500;

/** The `data` of the review's chain (spec/interface/local-pr.md, 「応答とエラー」). */
Json review_data(const Json& pull_request) {
    Json out = Json::object();
    put(out, "localPrId", member(&pull_request, "id"));
    for (const char* key : {"number", "baseSha", "checkStatus"})
        if (const Json* value = member(&pull_request, key); !js::nullish(value)) out[key] = *value;
    // The commit the verdict is about: the review's own fixes move it past the submitted head.
    const Json* check = member(&pull_request, "checkStatus");
    const bool decided = js::equals(check, "test_ok") || js::equals(check, "action_required");
    const Json* reviewed = decided ? member(&pull_request, "reviewedHeadSha") : nullptr;
    const Json* head = js::coalesce(reviewed, member(&pull_request, "headSha"));
    if (!js::nullish(head)) out["headSha"] = *head;
    if (const Json* status = member(&pull_request, "status"); !js::nullish(status)) out["prStatus"] = *status;
    Json reasons = Json::array();
    for (const Json& reason : array_items(member(&pull_request, "reasons"))) {
        if (reasons.size() == kMaxReasons) break;
        reasons.push_back(js::slice_units(js::to_string(&reason), kMaxReasonUnits));
    }
    out["reasons"] = reasons;
    out["merged"] = js::equals(member(&pull_request, "status"), "merged");
    return out;
}

} // namespace

void LocalPrReporter::tell(const Json* job_id, Json fact, const Json* local_pr_id) const {
    if (!options_.journal || js::nullish(job_id)) return;
    try {
        if (local_pr_id != nullptr) {
            const Json pull_request = store_.get_pull_request(*local_pr_id);
            if (js::truthy(&pull_request)) fact["data"] = review_data(pull_request);
        }
        options_.journal(js::to_string(job_id), fact);
    } catch (const std::exception& error) {
        std::cerr << "Revisor could not write a review's journal: " << error.what() << "\n" << std::flush;
    }
}

void LocalPrReporter::tell_step(const Json& job, const char* type, const char* step, Json result) const {
    Json fact = {{"type", type}, {"step", step}};
    if (result.is_object()) fact["result"] = std::move(result);
    tell(member(&job, "id"), std::move(fact));
}

void LocalPrReporter::superseded(const Json& job_id) const { tell(&job_id, {{"type", "superseded"}}); }

void LocalPrReporter::review_step(const Json& checkpoint) {
    if (!options_.journal) return;
    const Json job = {{"id", value_or(member(&checkpoint, "jobId"), nullptr)}, {"request", checkpoint}};
    if (!is_current(job)) {
        superseded(job["id"]);
        return;
    }
    Json fact = Json::object();
    for (const char* key : {"type", "step", "result"})
        if (const Json* value = member(&checkpoint, key)) fact[key] = *value;
    tell(&job["id"], std::move(fact));
}

void LocalPrReporter::continue_after(const Json& job, const Json& local_pr_id, bool passed) const {
    if (!options_.after_completed) return;
    if (passed) tell_step(job, "begun", "auto-merge");
    try {
        options_.after_completed(local_pr_id);
    } catch (...) {
    }
    if (!passed || !options_.journal) return;
    try {
        const Json pull_request = store_.get_pull_request(local_pr_id);
        Json result = {{"merged", js::equals(member(&pull_request, "status"), "merged")}};
        if (const Json* reason = member(member(&pull_request, "autoMerge"), "reason"); js::is_string(reason))
            result["reason"] = js::slice_units(reason->get<std::string>(), kMaxReasonUnits);
        tell_step(job, "ended", "auto-merge", std::move(result));
    } catch (const std::exception&) {
        // The chain's last fact ends the unit.
    }
}

void LocalPrReporter::queued(const Json& job) {
    const Json* request = member(&job, "request");
    const Json local_pr_id = value_or(member(request, "localPrId"), Json());
    if (options_.journal) {
        const Json before = store_.get_pull_request(local_pr_id);
        const Json* previous = member(&before, "jobId");
        if (!js::nullish(previous) && !js::strict_equals(previous, member(&job, "id"))) superseded(*previous);
    }
    Json report_input = Json::object();
    put(report_input, "attemptId", member(&job, "id"));
    put(report_input, "headSha", member(request, "headSha"));
    report_input["at"] = now();
    report_input["content"] = "Review queued.";
    Json patch = Json::object();
    put(patch, "jobId", member(&job, "id"));
    patch["checkStatus"] = "queued";
    patch["reviewLane"] = value_or(member(request, "reviewLane"), "standard");
    patch["reviewReport"] = create_review_report(report_input);
    store_.update_pull_request(local_pr_id, patch);
    if (!options_.journal) return;
    Json fact = {{"type", "queued"}, {"lane", patch["reviewLane"]}};
    if (options_.jobs_ahead) fact["ahead"] = options_.jobs_ahead(job);
    tell(member(&job, "id"), std::move(fact), &local_pr_id);
}

void LocalPrReporter::running(const Json& job) {
    if (!is_current(job)) {
        superseded(value_or(member(&job, "id"), nullptr));
        return;
    }
    const Json* request = member(&job, "request");
    const Json id = value_or(member(request, "localPrId"), Json());
    const Json pull_request = store_.get_pull_request(id);
    const Json* existing_report = member(&pull_request, "reviewReport");
    Json report = existing_report == nullptr ? Json(Json::value_t::discarded) : *existing_report;
    const std::string at = now();
    Json start = Json::object();
    start["id"] = "review-start";
    start["kind"] = "review";
    start["label"] = "Review started";
    start["status"] = "running";
    start["at"] = at;
    start["content"] = "Review worker started.";
    const Json options = attempt_options(member(&job, "id"), member(request, "headSha"));
    report = update_review_report(ptr(report), &start, &options);
    for (const Json& stage : planned_review_stages(job)) {
        const std::string name = js::to_string(&stage);
        Json entry = Json::object();
        entry["id"] = "stage:" + name;
        entry["kind"] = "check";
        entry["label"] = name + " check";
        entry["status"] = "queued";
        entry["at"] = at;
        entry["content"] = "Check queued.";
        report = update_review_report(ptr(report), &entry, nullptr);
    }
    const Json* reused = member(request, "reusedStages");
    if (!js::nullish(reused)) {
        if (!reused->is_array()) js::throw_type_error("job.request.reusedStages is not iterable");
        for (const Json& stage : *reused) {
            const std::string name = js::to_string(&stage);
            Json entry = Json::object();
            entry["id"] = "stage:" + name + ":result";
            entry["kind"] = "check";
            entry["label"] = name + " check";
            entry["status"] = "skipped";
            entry["at"] = at;
            entry["content"] = "Reused from an equivalent completed review stage.";
            report = update_review_report(ptr(report), &entry, nullptr);
        }
    }
    Json patch = Json::object();
    patch["checkStatus"] = "running";
    put(patch, "reviewReport", ptr(report));
    store_.update_pull_request(id, patch);
    tell(member(&job, "id"), {{"type", "ended"}, {"step", "queue"}}, &id);
    tell_step(job, "begun", "workspace");
}

void LocalPrReporter::review_stage_started(const Json& checkpoint) {
    const Json* stage = member(&checkpoint, "stage");
    if (!is_review_stage(stage)) throw js::ThrownError("Error", "Unknown review stage '" + js::to_string(stage) + "'.");
    const Json id = value_or(member(&checkpoint, "localPrId"), Json());
    const Json pull_request = store_.get_pull_request(id);
    if (!js::truthy(&pull_request) || !js::strict_equals(member(&pull_request, "jobId"), member(&checkpoint, "jobId"))
        || !same_head(member(&pull_request, "headSha"), member(&checkpoint, "headSha")))
        return;
    Json entry = Json::object();
    entry["id"] = "stage:" + js::to_string(stage) + ":start";
    entry["kind"] = "check";
    entry["label"] = js::to_string(stage) + " check";
    entry["status"] = "running";
    entry["at"] = js::nullish(member(&checkpoint, "at")) ? Json(now()) : *member(&checkpoint, "at");
    entry["content"] = "Check started.";
    Json options = Json::object();
    put(options, "attemptId", member(&checkpoint, "jobId"));
    put(options, "headSha", member(&checkpoint, "headSha"));
    Json patch = Json::object();
    patch["reviewReport"] = update_review_report(member(&pull_request, "reviewReport"), &entry, &options);
    store_.update_pull_request(id, patch);
}

void LocalPrReporter::review_ci_started(const Json& checkpoint) { record_ci_progress(checkpoint, "start"); }
void LocalPrReporter::review_ci_result(const Json& checkpoint) { record_ci_progress(checkpoint, "result"); }

void LocalPrReporter::record_ci_progress(const Json& checkpoint, const char* phase) {
    const Json id = value_or(member(&checkpoint, "localPrId"), Json());
    const Json pull_request = store_.get_pull_request(id);
    if (!js::truthy(&pull_request) || !js::strict_equals(member(&pull_request, "jobId"), member(&checkpoint, "jobId"))
        || !same_head(member(&pull_request, "headSha"), member(&checkpoint, "headSha")))
        return;
    const Json* check = member(&checkpoint, "check");
    const Json* name_value = member(check, "name");
    const std::string name = js::nullish(name_value) ? "registered-check" : js::to_string(name_value);
    const bool is_start = std::string(phase) == "start";
    Json entry = Json::object();
    entry["id"] = "ci:" + name + ":" + phase;
    entry["kind"] = "check";
    entry["label"] = name;
    const Json* status = member(check, "status");
    entry["status"] = is_start ? std::string("running") : js::nullish(status) ? std::string("unknown") : js::to_string(status);
    entry["at"] = js::nullish(member(&checkpoint, "at")) ? Json(now()) : *member(&checkpoint, "at");
    if (is_start) entry["content"] = "Registered check started.";
    else put(entry, "content", check);
    Json options = Json::object();
    put(options, "attemptId", member(&checkpoint, "jobId"));
    put(options, "headSha", member(&checkpoint, "headSha"));
    Json patch = Json::object();
    patch["reviewReport"] = update_review_report(member(&pull_request, "reviewReport"), &entry, &options);
    store_.update_pull_request(id, patch);
}

void LocalPrReporter::review_stage_completed(const Json& checkpoint) {
    const Json* stage = member(&checkpoint, "stage");
    if (!is_review_stage(stage)) throw js::ThrownError("Error", "Unknown review stage '" + js::to_string(stage) + "'.");
    const Json id = value_or(member(&checkpoint, "localPrId"), Json());
    const Json* job_id = member(&checkpoint, "jobId");
    const Json* head_sha = member(&checkpoint, "headSha");
    const Json pull_request = store_.get_pull_request(id);
    if (!js::truthy(&pull_request) || (!js::nullish(job_id) && !js::strict_equals(member(&pull_request, "jobId"), job_id))
        || !same_head(member(&pull_request, "headSha"), head_sha))
        return;
    Json payload = js::spread_copy(checkpoint);
    for (const char* key : {"localPrId", "jobId", "stage", "headSha"}) js::erase_key(payload, key);
    const Json detail = review_report_entry(stage, &payload);
    Json patch = stage_outcome_projection(stage, &payload);
    const Json progress = stage_progress_record(&pull_request);
    if (js::equals(stage, "security") && !security_stage_completed(member(&payload, "security"))) {
        patch["reviewStages"] = progress;
    } else {
        const Json at = now();
        patch["reviewStages"] = with_completed_stage(ptr(progress), stage, head_sha, &at);
    }
    Json entry = Json::object();
    entry["id"] = "stage:" + js::to_string(stage) + ":result";
    js::spread_into(entry, detail);
    entry["status"] = checkpoint_status(stage, &payload);
    entry["at"] = now();
    Json options = Json::object();
    const Json* current_job = member(&pull_request, "jobId");
    if (!js::nullish(current_job)) options["attemptId"] = *current_job;
    else if (!js::nullish(job_id)) options["attemptId"] = *job_id;
    else options["attemptId"] = "legacy:" + js::to_string(head_sha);
    put(options, "headSha", head_sha);
    patch["reviewReport"] = update_review_report(member(&pull_request, "reviewReport"), &entry, &options);
    store_.update_pull_request(id, patch);
}

void LocalPrReporter::narrative_reconciled(const Json& local_pr_id, const Json& narrative) {
    const Json pull_request = store_.get_pull_request(local_pr_id);
    if (!js::truthy(&pull_request)) return;
    const Json* head_sha = member(&narrative, "headSha");
    const Json* title = member(&narrative, "title");
    const Json* body = member(&narrative, "body");
    if (!js::is_string(head_sha) || !js::is_string(body) || body->get<std::string>().empty()) return;
    const bool title_string = js::is_string(title);
    if (!((title != nullptr && title->is_null()) || (title_string && !title->get<std::string>().empty()))) return;
    if (!same_head(member(&pull_request, "headSha"), head_sha)) return;
    Json patch = Json::object();
    if (title_string) patch["title"] = *title;
    patch["body"] = *body;
    Json record = Json::object();
    record["headSha"] = *head_sha;
    record["adjustedTitle"] = title_string;
    record["at"] = now();
    patch["narrative"] = record;
    store_.update_pull_request(local_pr_id, patch);
    if (store_.append_pull_request_event) {
        Json event = Json::object();
        event["event"] = "narrative";
        event["message"] = title_string
            ? "タイトルを内容に合わせて更新し、解説を追加しました (旧: " + js::to_string(member(&pull_request, "title")) + ")"
            : std::string("本文に解説を追加しました");
        event["tone"] = "idle";
        store_.append_pull_request_event(local_pr_id, event);
    }
}

void LocalPrReporter::completed(const Json& job) {
    if (!is_current(job)) {
        superseded(value_or(member(&job, "id"), nullptr));
        return;
    }
    const Json* request = member(&job, "request");
    const Json* result = member(&job, "result");
    const Json id = value_or(member(request, "localPrId"), Json());
    const bool passed = js::equals(member(result, "conclusion"), "success");
    const Json pull_request = store_.get_pull_request(id);
    const Json not_failed = false;
    Json patch = logic::completed_risk_cycle(&pull_request, &job, &not_failed);
    const Json* reviewed_head = js::coalesce(member(result, "reviewedHeadSha"), member(request, "headSha"));
    patch["checkStatus"] = passed ? "test_ok" : "action_required";
    put(patch, "reviewedHeadSha", reviewed_head);
    patch["reviewer"] = value_or(member(result, "reviewer"), nullptr);
    const Json at = now();
    patch["reviewStages"] = stage_progress_from_result(result, reviewed_head, &at);
    patch["reusedStages"] = value_or(member(result, "reusedStages"), value_or(member(request, "reusedStages"), Json::array()));
    patch["ci"] = value_or(member(result, "ci"), Json::array());
    patch["anatomia"] = analysis_projection(result);
    patch["anatomiaGate"] = anatomia_gate_projection(result);
    patch["leakage"] = value_or(member(result, "leakage"), nullptr);
    patch["security"] = value_or(member(result, "security"), nullptr);
    patch["reasons"] = value_or(member(result, "reasons"), Json::array());
    patch["advisories"] = value_or(member(result, "advisories"), Json::array());
    patch["humanQuestion"] = value_or(member(result, "humanQuestion"), nullptr);
    patch["reviewPlan"] = value_or(member(result, "plan"), nullptr);
    patch["reviewerOutput"] = value_or(member(result, "reviewerOutput"), nullptr);
    patch["antipatterns"] = value_or(member(result, "antipatterns"), nullptr);
    patch["mergeRisk"] = value_or(member(result, "mergeRisk"), nullptr);
    patch["runtimeVerification"] = value_or(member(result, "runtimeVerification"), nullptr);
    patch["geniusGuidance"] = value_or(member(result, "geniusGuidance"), nullptr);
    Json final_entry = Json::object();
    final_entry["id"] = "final";
    js::spread_into(final_entry, final_review_report_entry(result, nullptr));
    final_entry["at"] = now();
    const Json options = attempt_options(member(&job, "id"), member(request, "headSha"));
    const Json updated = update_review_report(member(&pull_request, "reviewReport"), &final_entry, &options);
    const Json finished = finish_unrun_stages(ptr(updated), job, "Not run because the review reached its terminal result.", now());
    put(patch, "reviewReport", ptr(finished));
    store_.update_pull_request(id, patch);
    const Json* gate = member(result, "anatomiaGate");
    if (js::truthy(gate) && store_.append_pull_request_event) {
        Json event = Json::object();
        event["event"] = "anatomia_gate";
        put(event, "message", member(gate, "message"));
        event["tone"] = anatomia_gate_tone(member(gate, "status"));
        store_.append_pull_request_event(id, event);
    }
    tell(member(&job, "id"),
         {{"type", "verdict"}, {"checkStatus", patch["checkStatus"]}, {"reasons", array_items(&patch["reasons"]).size()}}, &id);
    announce_review_status(passed ? "review_passed" : "review_failed", id);
    continue_after(job, id, passed);
    tell(member(&job, "id"), {{"type", "closed"}}, &id);
    announce(id);
}

void LocalPrReporter::failed(const Json& job) {
    if (!is_current(job)) {
        superseded(value_or(member(&job, "id"), nullptr));
        return;
    }
    const Json* request = member(&job, "request");
    const Json id = value_or(member(request, "localPrId"), Json());
    const Json pull_request = store_.get_pull_request(id);
    const Json failed_flag = true;
    Json patch = logic::completed_risk_cycle(&pull_request, &job, &failed_flag);
    const Json* error = member(&job, "error");
    const Json message = js::truthy(error) ? *error : Json("The local review worker failed.");
    patch["checkStatus"] = "failed";
    patch["error"] = message;
    const Json null_result = nullptr;
    Json final_entry = Json::object();
    final_entry["id"] = "final";
    js::spread_into(final_entry, final_review_report_entry(&null_result, &message));
    final_entry["at"] = now();
    const Json options = attempt_options(member(&job, "id"), member(request, "headSha"));
    const Json updated = update_review_report(member(&pull_request, "reviewReport"), &final_entry, &options);
    const Json finished = finish_unrun_stages(ptr(updated), job, "Not run because the review worker failed.", now());
    put(patch, "reviewReport", ptr(finished));
    store_.update_pull_request(id, patch);
    tell(member(&job, "id"), {{"type", "failed"}}, &id);
    announce_review_status("review_failed", id);
    const Json* risk = member(request, "riskReassessment");
    if (risk != nullptr && risk->is_boolean() && risk->get<bool>()) continue_after(job, id, false);
    announce(id);
}

void LocalPrReporter::conflicted(const Json& job, const std::string& reason) {
    if (!is_current(job)) {
        superseded(value_or(member(&job, "id"), nullptr));
        return;
    }
    const Json* request = member(&job, "request");
    const Json id = value_or(member(request, "localPrId"), Json());
    const Json pull_request = store_.get_pull_request(id);
    Json result = Json::object();
    result["conclusion"] = "action_required";
    result["reasons"] = Json::array({reason});
    Json patch = Json::object();
    patch["checkStatus"] = "action_required";
    patch["reasons"] = result["reasons"];
    Json final_entry = Json::object();
    final_entry["id"] = "final";
    js::spread_into(final_entry, final_review_report_entry(&result, nullptr));
    final_entry["at"] = now();
    const Json options = attempt_options(member(&job, "id"), member(request, "headSha"));
    const Json updated = update_review_report(member(&pull_request, "reviewReport"), &final_entry, &options);
    const Json finished = finish_unrun_stages(ptr(updated), job, "Not run because the head conflicts with its base.", now());
    put(patch, "reviewReport", ptr(finished));
    store_.update_pull_request(id, patch);
    tell(member(&job, "id"), {{"type", "verdict"}, {"checkStatus", patch["checkStatus"]}, {"reasons", 1}}, &id);
    tell(member(&job, "id"), {{"type", "closed"}}, &id);
    announce_review_status("review_failed", id);
    announce(id);
}

} // namespace revisor::worker
