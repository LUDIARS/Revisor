// Domain: runtime-execution
// Runs an Augur execution plan (spec/feature/plan-execution.md): starts the plan's nodes as this
// process's own children in the order and under the limits plan_scheduler.hpp decides, stops them,
// and writes one NodeOutcome per node for `augur tests ingest` / `seal`. Each child runs in its own
// process group / Job Object (lapilli::process::run), so a timeout or a cancel ends the whole tree.
//
// It has no Node counterpart, and nothing in the review flow calls it yet: `revisor-native plan-run`
// is its only entry.
#pragma once

#include "worker/plan_scheduler.hpp"
#include "worker/process.hpp"

#include <atomic>
#include <cstddef>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>

namespace revisor::worker {

/** Thread-safety: thread-compatible; only `cancel` may be set from another thread. */
struct PlanRunOptions {
    /** The checkout the nodes run in; every launch.cwd resolves inside it. */
    std::filesystem::path worktree;
    /** Receives <nodeId>.json / .stdout / .stderr. */
    std::filesystem::path outcomes;
    long long generation = 0;
    PlanCapacity capacity;
    /** The variables launch.envAllow picks from (unset: this process's environment). */
    std::optional<EnvList> environment;
    /** Cap of each of stdout and stderr of a node; beyond it the node ends as output_overflow. */
    std::size_t max_output_bytes = 64u << 20;
    /** Polled; once true the run is cancelled (cleanups of started setups still run). */
    const std::atomic<bool>* cancel = nullptr;
    /** Unset: leases private to this run. */
    LeaseTable* leases = nullptr;
    /** Runner-side fencing for speculative runs. Polled only by the scheduler thread. */
    std::function<bool(const PlanScheduler&)> stop_requested;
    std::string expected_tree;
    std::string expected_head;
};

Json outcome_environment(const PlanNode& node);

/**
 * Runs the plan to its end and returns the run summary (capacity, wall time, per-node timings, the
 * prediction timeline). Throws PlanError for a plan it refuses and std::runtime_error when the
 * worktree or the outcome directory cannot be used. A node's own failure is never an exception.
 */
Json run_execution_plan(const Json& plan, const PlanRunOptions& options);

/**
 * The git tree hash of the worktree as it is on disk: tracked changes and untracked files that are
 * not ignored, read through a copy of the index (the real index is not touched). Throws
 * std::runtime_error when git fails.
 */
std::string worktree_tree_hash(const std::filesystem::path& worktree);

} // namespace revisor::worker
