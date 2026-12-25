// Domain: review-gate
// codex-security: src/security-scan.mjs.
#pragma once

#include "lapilli/json.hpp"

#include <string>

namespace revisor::worker {

using lapilli::Json;

Json skipped_security_scan(const std::string& reason);
/** runSecurityScan({ worktreePath, diffBase, settings, timeoutMs }). */
Json run_security_scan(const std::string& worktree_path, const std::string& diff_base, const Json& settings,
                       long long timeout_ms = 30LL * 60'000);

} // namespace revisor::worker
