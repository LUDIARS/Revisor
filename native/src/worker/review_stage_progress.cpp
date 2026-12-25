// Domain: review-plan
#include "worker/review_stage_progress.hpp"

#include "common/js_json.hpp"
#include "common/js_ops.hpp"
#include "worker/registered_tests.hpp"
#include "worker/support.hpp"

namespace revisor::worker {

using namespace detail;

namespace {

bool same_sha(const Json* left, const Json* right) {
    return is_string(left) && is_string(right) && !left->get<std::string>().empty()
           && lower(left->get<std::string>()) == lower(right->get<std::string>());
}

/** A property key from a value, as `object[value]` converts it. */
std::string property_key(const Json& value) { return js::to_string(&value); }

} // namespace

const Json& review_progress_stages() {
    static const Json stages = Json::array({"anatomia", "tests", "review", "security"});
    return stages;
}

const Json& deterministic_review_stages() {
    static const Json stages = Json::array({"anatomia", "tests", "security"});
    return stages;
}

bool security_stage_completed(const Json* security) {
    const Json* status = member(security, "status");
    if (js::equals(status, "passed")) return true;
    return js::equals(status, "skipped") && js::equals(member(security, "reason"), "レビュー計画に不要なため");
}

Json stage_progress_record(const Json* pull_request) {
    const Json* stored = member(pull_request, "reviewStages");
    if (is_object_like(stored)) return *stored;
    const Json* completed = member(pull_request, "intentReviewCompleted");
    const Json* head = member(pull_request, "reviewedHeadSha");
    if (completed != nullptr && completed->is_boolean() && completed->get<bool>() && is_string(head)) {
        Json entry = Json::object();
        entry["completed"] = true;
        entry["headSha"] = *head;
        entry["at"] = nullptr;
        Json out = Json::object();
        out["review"] = entry;
        return out;
    }
    return Json::object();
}

Json reviewed_head_sha_of(const Json* pull_request) {
    const Json progress = stage_progress_record(pull_request);
    const Json* staged = member(member(&progress, "review"), "headSha");
    if (is_string(staged) && !staged->get<std::string>().empty()) return *staged;
    const Json* completed = member(pull_request, "reviewedHeadSha");
    if (is_string(completed) && !completed->get<std::string>().empty()) return *completed;
    return nullptr;
}

Json with_completed_stage(const Json* progress, const Json* stage, const Json* head_sha, const Json* at) {
    if (stage == nullptr || !contains_value(review_progress_stages(), *stage))
        plain_error("Unknown review stage '" + js::to_string(stage) + "'.");
    Json out = progress != nullptr && is_object_like(progress) ? js::spread_copy(*progress) : Json::object();
    Json entry = Json::object();
    entry["completed"] = true;
    entry["headSha"] = js::to_string(head_sha);
    entry["at"] = at == nullptr ? Json(nullptr) : *at;
    out[property_key(*stage)] = entry;
    return out;
}

bool stage_payload_present(const Json* pull_request, const Json* stage) {
    if (js::equals(stage, "anatomia")) {
        const Json* anatomia = member(pull_request, "anatomia");
        return js::truthy(member(anatomia, "domain")) && js::truthy(member(anatomia, "quality"))
               && js::truthy(member(anatomia, "architecture"));
    }
    if (js::equals(stage, "tests")) return js::is_array(member(pull_request, "ci"));
    if (js::equals(stage, "security")) return security_stage_completed(member(pull_request, "security"));
    return true;
}

Json completed_stages_for_head(const Json* pull_request, const Json* options) {
    const Json progress = stage_progress_record(pull_request);
    const Json* head_sha = member(options, "headSha");
    const bool content_unchanged = js::truthy(member(options, "contentUnchanged"));
    Json completed = Json::array();
    for (const Json& stage : review_progress_stages()) {
        const Json* entry = member(&progress, stage.get<std::string>());
        if (!js::truthy(entry)) continue;
        const Json* done = member(entry, "completed");
        if (done == nullptr || !done->is_boolean() || !done->get<bool>()) continue;
        if (!content_unchanged && !same_sha(member(entry, "headSha"), head_sha)) continue;
        if (!stage_payload_present(pull_request, &stage)) continue;
        completed.push_back(stage);
    }
    return completed;
}

Json retained_stage_progress(const Json* pull_request, const Json* reused_stages, const Json* head_sha) {
    const Json progress = stage_progress_record(pull_request);
    Json retained = Json::object();
    for (const Json& stage : iterate(reused_stages)) {
        const Json* entry = member(&progress, property_key(stage));
        if (!js::truthy(entry)) continue;
        const Json* done = member(entry, "completed");
        if (done == nullptr || !done->is_boolean() || !done->get<bool>()) continue;
        Json kept = Json::object();
        kept["completed"] = true;
        kept["headSha"] = js::to_string(head_sha);
        const Json* at = member(entry, "at");
        kept["at"] = js::nullish(at) ? Json(nullptr) : *at;
        retained[property_key(stage)] = kept;
    }
    return retained.empty() ? Json(nullptr) : retained;
}

Json retained_stage_projection(const Json* pull_request, const Json* reused_stages) {
    const Json stages = reused_stages != nullptr && reused_stages->is_array() ? *reused_stages : Json::array();
    auto has = [&stages](const char* name) { return contains_value(stages, Json(name)); };
    auto value_or = [pull_request](const char* key, const Json& fallback) {
        const Json* value = member(pull_request, key);
        return js::nullish(value) ? fallback : *value;
    };
    Json out = Json::object();
    if (has("anatomia")) out["anatomia"] = value_or("anatomia", nullptr);
    if (has("tests")) out["ci"] = value_or("ci", Json::array());
    if (has("security")) out["security"] = value_or("security", nullptr);
    if (has("review")) {
        out["reviewer"] = value_or("reviewer", nullptr);
        out["reviewPlan"] = value_or("reviewPlan", nullptr);
        out["reviewerOutput"] = value_or("reviewerOutput", nullptr);
        out["antipatterns"] = value_or("antipatterns", nullptr);
    }
    return out;
}

Json stage_progress_from_result(const Json* result, const Json* head_sha, const Json* at) {
    Json entry = Json::object();
    entry["completed"] = true;
    entry["headSha"] = js::to_string(head_sha);
    entry["at"] = at == nullptr ? Json(nullptr) : *at;
    Json progress = Json::object();
    const Json* intent = member(result, "intentReviewCompleted");
    if (intent != nullptr && intent->is_boolean() && intent->get<bool>()) progress["review"] = entry;
    const Json* analysis = member(result, "analysis");
    if (js::truthy(member(analysis, "domain")) && js::truthy(member(analysis, "quality"))
        && js::truthy(member(analysis, "architecture")))
        progress["anatomia"] = entry;
    const Json* ci = member(result, "ci");
    if (tests_passed(ci == nullptr ? Json() : *ci)) progress["tests"] = entry;
    if (security_stage_completed(member(result, "security"))) progress["security"] = entry;
    return progress.empty() ? Json(nullptr) : progress;
}

} // namespace revisor::worker
