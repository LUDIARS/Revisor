// Domain: review-gate
// A risk notice that goes out once, and the one automatic second review of a risky change:
// src/risk-reassessment.mjs.
#pragma once

#include "lapilli/json.hpp"
#include "worker/reporter_store.hpp"

#include <functional>
#include <string>

namespace revisor::worker {

using lapilli::Json;

/** notify(event, reserved record) → the status string; throwing reads as "unknown". */
using RiskNotify = std::function<std::string(const std::string& event, const Json& pull_request)>;
void notify_risk_once(const ReporterStore& store, const Json& id, const std::string& event, const RiskNotify& notify,
                      const Clock& now);
/** handleRiskReassessment({ store, id, enabled, requeue, notify, now }). */
bool handle_risk_reassessment(const ReporterStore& store, const Json& id, const Json* enabled,
                              const std::function<void(const Json& reserved)>& requeue, const RiskNotify& notify,
                              const Clock& now);

} // namespace revisor::worker
