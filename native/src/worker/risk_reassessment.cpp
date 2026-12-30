// Domain: review-gate
#include "worker/risk_reassessment.hpp"

#include "cli/file_lock.hpp"
#include "common/js_json.hpp"
#include "common/js_ops.hpp"
#include "logic/merge_risk.hpp"
#include "logic/risk_reassessment.hpp"
#include "worker/reporter_values.hpp"

namespace revisor::worker {

using namespace reporter_values;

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

} // namespace revisor::worker
