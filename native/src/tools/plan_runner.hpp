// Domain: runtime-execution
#pragma once

#include <string>
#include <vector>

namespace revisor::tools {

/**
 * `revisor-native plan-run --plan <file> --worktree <dir> --outcomes <dir> [--generation <n>]
 *  [--max-parallel <n>] [--cpu <n>] [--ram-mb <n>]`: runs an Augur execution plan with
 * worker/plan_executor.hpp, writes one NodeOutcome per node into the outcome directory and prints
 * the run summary as JSON. Exit 0 once the plan ran (whatever its nodes did), 1 for a usage error
 * or a plan it refuses, 2 for an internal error.
 */
int run_plan_command(const std::vector<std::string>& args);

} // namespace revisor::tools
