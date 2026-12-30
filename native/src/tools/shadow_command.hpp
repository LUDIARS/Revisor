// Domain: native-parity
#pragma once

#include <string>
#include <vector>

namespace revisor::tools {

/**
 * `revisor-native shadow prepare|run|compare` (stage 5f): the shadow run. A copy of the production
 * state DB and fresh clones of the registered checkouts let the C++ worker review again PRs that the
 * Node worker already reviewed, so the two verdicts can be compared. It never writes to the
 * production state DB, its checkouts or its branches, sends no notice and merges nothing.
 *
 *   prepare --work DIR --pr ID [--pr ID...] [--source-db PATH]
 *       copies the state DB (read-only on the source) to DIR/revisor.db, clones each PR's repository
 *       to DIR/checkouts, points the copy at those clones, writes DIR/baseline.json (the Node
 *       verdicts) and queues a forced review of each PR in the copy.
 *   run --work DIR
 *       drains the copy's queue with the C++ worker (no notice, no merge).
 *   compare --work DIR
 *       compares the C++ verdicts in the copy with the baseline; writes DIR/report.json.
 */
int run_shadow_command(const std::vector<std::string>& args);

} // namespace revisor::tools
