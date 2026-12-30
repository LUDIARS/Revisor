// Domain: runtime-execution
// Optional, runner-side coordination for plan-run. No remote dispatch or review authority.
#pragma once

#include "worker/plan_executor.hpp"

#include <filesystem>
#include <functional>
#include <string>

namespace revisor::worker {

struct Speculation {
    std::filesystem::path pool; // private to the trusted CI controller, shared by all its plans
    Json ticket;                // supplied out of band, never by the checkout
    Json seal;                  // null when starting, an Augur RunRecord when reconciling
};

/** One call per runner. Emit a pending decision, then wait for the real executor. */
Json run_speculative(const Json& plan, PlanRunOptions options, const Speculation& request,
                     const std::function<void(const Json&)>& decision);

} // namespace revisor::worker
