// Domain: runtime-execution
// The scheduler of an Augur execution plan (spec/feature/plan-execution.md): which nodes of the
// plan may start now, in which order, under a capacity and resource leases, and the advisory pass
// prediction of the run. Pure and deterministic: no I/O, no threads, no clock. The executor
// (plan_executor.hpp) drives it and is the only caller that touches processes.
//
// It has no Node counterpart: the Node version starts one `augur tests run` per domain and bus
// (src/ci.mjs). Nothing in the review flow calls it yet.
#pragma once

#include "lapilli/json.hpp"

#include <map>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

namespace revisor::worker {

using lapilli::Json;

/** A plan the scheduler refuses. `code` is the contract's error code (plan_cycle, ...). */
class PlanError : public std::runtime_error {
public:
    PlanError(std::string code, const std::string& what) : std::runtime_error(what), code_(std::move(code)) {}
    [[nodiscard]] const std::string& code() const noexcept { return code_; }

private:
    std::string code_;
};

struct LeaseRequest {
    std::string id;
    /** false: shared. An unknown mode in the plan is read as exclusive. */
    bool exclusive = true;
    std::string scope;
};

struct PlanNode {
    std::string id;
    long long order = 0;
    /** "setup" | "test" | "cleanup". */
    std::string role;
    std::vector<std::string> test_ids;
    std::vector<std::string> requires_ids;
    /** role cleanup: the setup node it cleans up after. */
    std::optional<std::string> cleanup_of;
    std::vector<LeaseRequest> resources;
    /** isolation: declared. Anything else is "unknown": the node runs alone. */
    bool isolation_declared = false;
    /** failing | unknown | volatile | exposed | stable (a missing or unrecognized value is unknown). */
    std::string predictability;
    double cpu = 1;
    double ram_mb = 0;
    /** The node as the plan gave it (launch, environment, ...). */
    Json raw;
};

struct ParsedPlan {
    std::string execution_plan_id;
    std::string plan_digest;
    /** Ascending `order`. */
    std::vector<PlanNode> nodes;
};

/**
 * Reads and validates an execution plan. Throws PlanError: schema_unsupported, plan_invalid,
 * plan_duplicate_id, plan_unknown_requirement, plan_invalid_role, plan_cycle.
 */
ParsedPlan parse_execution_plan(const Json& plan);

/** How much may run at once. A limit of zero or less is "no limit" (max_parallel: at least one). */
struct PlanCapacity {
    int max_parallel = 1;
    double cpu = 0;
    double ram_mb = 0;
};

/**
 * Resource leases. A request is granted whole or not at all. shared + shared coexist, exclusive is
 * alone. Arrival order is kept per resource: a holder that has asked and waits is not overtaken by
 * a later request that is incompatible with it (shared may join earlier shared waiters).
 */
class LeaseTable {
public:
    virtual ~LeaseTable() = default;
    /** Grants every request to `holder`, or none; a refused holder waits in arrival order. */
    virtual bool try_acquire(const std::string& holder, const std::vector<LeaseRequest>& requests) = 0;
    /** Releases what `holder` holds and forgets its waiting. */
    virtual void release(const std::string& holder) = 0;
    /** Who a waiting `holder` waits for, in name order (holders and earlier waiters). */
    virtual std::vector<std::string> blockers(const std::string& holder) const = 0;
    /** True when only this process uses the table: a wait nobody here can end is a deadlock. */
    virtual bool local_only() const = 0;
};

/** Leases kept in this process (one plan run; a host-wide table comes later). */
class InProcessLeaseTable : public LeaseTable {
public:
    bool try_acquire(const std::string& holder, const std::vector<LeaseRequest>& requests) override;
    void release(const std::string& holder) override;
    std::vector<std::string> blockers(const std::string& holder) const override;
    bool local_only() const override { return true; }

private:
    struct Hold {
        std::string holder;
        bool exclusive = true;
    };
    struct Waiter {
        long long sequence = 0;
        std::vector<LeaseRequest> requests;
        /** The resources this waiter is refused on right now. */
        std::set<std::string> waits_on;
        std::set<std::string> blocked_by;
    };
    std::map<std::string, std::vector<Hold>> holds_;
    std::map<std::string, Waiter> waiters_;
    long long next_sequence_ = 0;
};

enum class PlanNodeState { queued, waiting_resource, running, terminal };

struct PlanNodeView {
    std::string id;
    long long order = 0;
    std::string role;
    std::string predictability;
    PlanNodeState state = PlanNodeState::queued;
    /** on_started was called (a node refused before launch never was). */
    bool started = false;
    /** exited | timed_out | cancelled | not_started | launch_failed | output_overflow (terminal only). */
    std::string termination;
    std::optional<int> exit_code;
    /** not_started only: the nodes that caused it. */
    std::vector<std::string> blocked_by;
};

struct PlanPrediction {
    /** continue | uncertain | hold. Advisory: it never changes a node's termination. */
    std::string verdict;
    /** node_failed:<id> | remaining_failing:<id> | cancelled | remaining_uncertain:<n> | remaining_stable:<n> | all_passed. */
    std::string reason;
};

/** The part of a prediction reason before the colon. */
std::string prediction_reason_class(const std::string& reason);

/** Not thread-safe: the caller serializes the calls. */
class PlanScheduler {
public:
    /** `leases` must outlive the scheduler. Lease holders are "<executionPlanId>/<nodeId>". */
    PlanScheduler(ParsedPlan plan, PlanCapacity capacity, LeaseTable& leases);

    /** The nodes to start now, in start order. They count as running from this call on. */
    std::vector<std::string> start_candidates();
    /** The node's process is about to run (after start_candidates named it). */
    void on_started(const std::string& node_id);
    /** The node ended. An unknown termination is kept as given and is never a success. */
    void on_finished(const std::string& node_id, const std::string& termination, std::optional<int> exit_code);
    /** Queued nodes become cancelled; running nodes are for the caller to stop; cleanups of started setups still run. */
    void cancel();
    [[nodiscard]] bool cancelled() const noexcept { return cancelled_; }
    /** After cancel(): the running nodes that are not cleanups. */
    [[nodiscard]] std::vector<std::string> nodes_to_stop() const;
    /** Every node is terminal. */
    [[nodiscard]] bool done() const;
    [[nodiscard]] int running_count() const;
    /** Nothing runs and something is left. Ask after start_candidates() returned nothing: every ready node then waits for a lease. */
    [[nodiscard]] bool stalled() const;
    /** Ends a stall of a local-only lease table: the first blocked node becomes not_started (blockedBy the lease holders). */
    void fail_stalled();
    [[nodiscard]] PlanPrediction prediction() const;
    [[nodiscard]] PlanNodeView node(const std::string& node_id) const;
    /** Every node, ascending `order`. */
    [[nodiscard]] std::vector<PlanNodeView> nodes() const;
    /** What the node waits for: its `requires`; a cleanup also its setup and that setup's group. */
    [[nodiscard]] std::vector<std::string> prerequisites(const std::string& node_id) const;
    [[nodiscard]] const ParsedPlan& plan() const noexcept { return plan_; }
    [[nodiscard]] const PlanCapacity& capacity() const noexcept { return capacity_; }

private:
    struct Slot {
        PlanNodeState state = PlanNodeState::queued;
        bool started = false;
        std::string termination;
        std::optional<int> exit_code;
        std::vector<std::string> blocked_by;
        /** setup: its outer lease is still held. */
        bool group_open = false;
        /** Where this node's requests go: the global table or the table of a covering setup. */
        std::map<std::string, std::vector<LeaseRequest>> requests_by_table;
        /** setup: the members of its group (transitive dependents and their cleanups), without its own cleanup. */
        std::set<std::size_t> members;
        std::optional<std::size_t> cleanup;
    };

    [[nodiscard]] std::size_t index_of(const std::string& node_id) const;
    [[nodiscard]] bool succeeded(std::size_t index) const;
    [[nodiscard]] bool terminal(std::size_t index) const { return slots_[index].state == PlanNodeState::terminal; }
    [[nodiscard]] bool ready(std::size_t index) const;
    [[nodiscard]] bool fits(std::size_t index, int running, double cpu, double ram_mb) const;
    [[nodiscard]] std::string holder_of(std::size_t index) const;
    bool acquire(std::size_t index);
    void release_node(std::size_t index);
    void finish(std::size_t index, const std::string& termination, std::optional<int> exit_code, std::vector<std::string> blocked_by);
    /** Applies what follows from the terminal nodes until nothing changes. */
    void settle();
    [[nodiscard]] std::vector<std::string> root_causes(std::size_t index) const;
    LeaseTable& table(const std::string& name);

    ParsedPlan plan_;
    PlanCapacity capacity_;
    LeaseTable& global_;
    std::map<std::string, InProcessLeaseTable> group_tables_;
    std::map<std::string, std::size_t> index_;
    std::vector<Slot> slots_;
    bool cancelled_ = false;
};

} // namespace revisor::worker
