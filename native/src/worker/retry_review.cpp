// Domain: review-plan
#include "worker/retry_review.hpp"

#include "common/js_ops.hpp"
#include "common/js_regex.hpp"
#include "common/js_string.hpp"
#include "worker/reporter_values.hpp"
#include "worker/review_stage_progress.hpp"

#include <vector>

namespace revisor::worker {

using namespace reporter_values;

namespace {

bool test(const js::JsRegex& regex, const Json* value) { return regex.test(js::to_string(value)); }

bool contains(const std::vector<std::string>& values, const std::string& value) {
    for (const std::string& item : values)
        if (item == value) return true;
    return false;
}

} // namespace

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

} // namespace revisor::worker
