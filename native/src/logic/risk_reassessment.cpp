// Domain: review-gate
#include "logic/risk_reassessment.hpp"

#include "common/js_ops.hpp"
#include "logic/human_decision.hpp"
#include "logic/merge_risk.hpp"

#include <cmath>
#include <string>

namespace revisor::logic {

using lapilli::Json;

std::string risk_reassessment_action(const Json* pull_request, const Json* enabled) {
    const Json* check = js::get(pull_request, "checkStatus");
    if (!js::truthy(enabled) || !js::truthy(pull_request) || !js::equals(js::get(pull_request, "status"), "open")
        || js::equals(check, "queued") || js::equals(check, "running"))
        return "none";
    const Json risk = effective_merge_risk(pull_request);
    const Json* score = js::get(&risk, "score");
    const bool finite = js::is_number(score) && std::isfinite(score->get<double>());
    const Json* state = js::get(js::get(pull_request, "riskReassessment"), "state");
    if (js::equals(state, "held")) return "hold";
    if (js::equals(state, "completed"))
        return finite && score->get<double>() < kRiskReassessmentThreshold && js::equals(check, "test_ok") ? "clear" : "hold";
    if (js::equals(state, "reserved") || js::equals(state, "failed")) return "hold";
    if (!finite || score->get<double>() < kRiskReassessmentThreshold) return "none";
    return js::truthy(js::get(pull_request, "humanQuestion")) || is_sole_genius_human_decision_hold(pull_request) ? "hold"
                                                                                                                  : "retry";
}

Json reset_risk_cycle_projection() { return Json{{"riskReassessment", nullptr}, {"riskNotices", nullptr}}; }

Json completed_risk_cycle(const Json* pull_request, const Json* job, const Json* failed) {
    const Json* cycle = js::get_strict(pull_request, "riskReassessment", "pr.riskReassessment");
    if (!js::equals(js::get(cycle, "state"), "reserved")) return Json::object();
    if (js::strict_equals(js::get(cycle, "originJobId"), js::get_strict(job, "id", "job.id"))) return Json::object();
    const Json* request = js::get_strict(job, "request", "job.request");
    const Json* flag = js::get_strict(request, "riskReassessment", "job.request.riskReassessment");
    if (!(flag && *flag == true)) return Json::object();
    Json next = *cycle;
    next["state"] = js::truthy(failed) ? "failed" : "completed";
    if (const Json* id = js::get(job, "id")) next["jobId"] = *id;
    else next.erase("jobId");
    const Json* reviewed = js::coalesce(js::get(js::get(job, "result"), "reviewedHeadSha"), js::get(request, "headSha"));
    if (reviewed) next["reviewedHeadSha"] = *reviewed;
    else next.erase("reviewedHeadSha");
    return Json{{"riskReassessment", std::move(next)}};
}

} // namespace revisor::logic
