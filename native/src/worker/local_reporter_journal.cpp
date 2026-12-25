// Domain: pr-notification
// What LocalPrReporter writes into the journal of a review, from which the server builds the review's chain.
#include "common/js_ops.hpp"
#include "common/js_string.hpp"
#include "common/js_value.hpp"
#include "worker/local_reporter.hpp"
#include "worker/reporter_values.hpp"

#include <cstddef>
#include <iostream>

namespace revisor::worker {

using namespace reporter_values;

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

} // namespace revisor::worker
