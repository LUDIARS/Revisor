// Domain: review-queue-scheduling
#pragma once

#include "cli/context.hpp"

#include <vector>
#include <string>

namespace revisor::tools {

/**
 * `revisor-native run-worker`: the short-lived review worker on the real state DB (stage 5d).
 * Like `revisor run-worker` it runs only when started by the server (REVISOR_DB_ROLE=worker).
 * Until stage 5e it has no merge, publication or notification side: a passed review is written to
 * the pull request, but nothing is merged and nobody is notified.
 */
int run_worker_command(const std::vector<std::string>& args);

/**
 * The worker's queue drain on `env`'s state DB. `quiet` is the shadow run (stage 5f): no notice
 * leaves and nothing is merged.
 */
int drain_review_queue(const cli::Env& env, bool quiet);

} // namespace revisor::tools
