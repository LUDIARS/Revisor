// Domain: review-gate
// The Augur blocks of a review (src/ci.mjs with augur-evidence and augur-test-buses).
#pragma once

#include "lapilli/json.hpp"
#include "worker/check_options.hpp"
#include "worker/test_units.hpp"

#include <functional>
#include <string>

namespace revisor::worker {

using lapilli::Json;

/** experienceEvidenceFor({ worktreePath, headSha, runIds }). */
Json experience_evidence_for(const std::string& worktree_path, const std::string& head_sha, const Json& run_ids);
/** augurBusPlanner(worktreePath)(domain): [{ bundle, bus, database }]. */
std::function<Json(const std::string&)> augur_bus_planner(const std::string& worktree_path);
/** augurOutcome(domain, result, durationMs, timeoutMs). */
Json augur_outcome(const std::string& domain, const Json& result, double duration_ms, double timeout_ms);
/** The blocks of every target domain and the experience row. */
Json run_augur_domain_bundles(const CheckOptions& options, const EnvList& env, const EnvList& database_env, TestUnits& chain);

} // namespace revisor::worker
