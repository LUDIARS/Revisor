// Domain: runtime-execution
// The scheduler of an Augur execution plan (plan_scheduler.hpp, spec/feature/plan-execution.md).
#include "worker/plan_scheduler.hpp"

#include <algorithm>
#include <cmath>
#include <functional>
#include <utility>

namespace revisor::worker {
namespace {

const char* const PLAN_SCHEMA = "augur.execution-plan/1";

std::string string_of(const Json& object, const char* key) {
    if (!object.is_object()) return "";
    const auto found = object.find(key);
    return found != object.end() && found->is_string() ? found->get<std::string>() : std::string();
}

std::vector<std::string> strings_of(const Json& object, const char* key, const std::string& node_id) {
    std::vector<std::string> out;
    if (!object.is_object()) return out;
    const auto found = object.find(key);
    if (found == object.end() || found->is_null()) return out;
    if (!found->is_array()) throw PlanError("plan_invalid", "node " + node_id + ": " + key + " must be an array");
    for (const Json& item : *found) {
        if (!item.is_string()) throw PlanError("plan_invalid", "node " + node_id + ": " + key + " must hold strings");
        out.push_back(item.get<std::string>());
    }
    return out;
}

double number_of(const Json& object, const char* key, double fallback) {
    if (!object.is_object()) return fallback;
    const auto found = object.find(key);
    if (found == object.end() || !found->is_number()) return fallback;
    const double value = found->get<double>();
    return std::isfinite(value) && value >= 0 ? value : fallback;
}

std::string normalized_predictability(const std::string& value) {
    for (const char* known : {"failing", "unknown", "volatile", "exposed", "stable"})
        if (value == known) return value;
    return "unknown";
}

PlanNode parse_node(const Json& raw) {
    if (!raw.is_object()) throw PlanError("plan_invalid", "a node must be an object");
    PlanNode node;
    node.raw = raw;
    node.id = string_of(raw, "nodeId");
    if (node.id.empty()) throw PlanError("plan_invalid", "a node has no nodeId");
    const auto order = raw.find("order");
    if (order == raw.end() || !order->is_number_integer())
        throw PlanError("plan_invalid", "node " + node.id + ": order must be an integer");
    node.order = order->get<long long>();
    node.role = string_of(raw, "role");
    if (node.role != "setup" && node.role != "test" && node.role != "cleanup")
        throw PlanError("plan_invalid_role", "node " + node.id + ": role must be setup, test or cleanup");
    node.test_ids = strings_of(raw, "testIds", node.id);
    node.requires_ids = strings_of(raw, "requires", node.id);
    const std::string cleanup_of = string_of(raw, "cleanupOf");
    if (!cleanup_of.empty()) node.cleanup_of = cleanup_of;
    if (node.role == "cleanup" && !node.cleanup_of)
        throw PlanError("plan_invalid_role", "node " + node.id + ": a cleanup names its setup in cleanupOf");
    if (node.role != "cleanup" && node.cleanup_of)
        throw PlanError("plan_invalid_role", "node " + node.id + ": only a cleanup has cleanupOf");
    const auto resources = raw.find("resources");
    if (resources != raw.end() && !resources->is_null()) {
        if (!resources->is_array()) throw PlanError("plan_invalid", "node " + node.id + ": resources must be an array");
        for (const Json& item : *resources) {
            LeaseRequest request;
            request.id = string_of(item, "id");
            if (request.id.empty()) throw PlanError("plan_invalid", "node " + node.id + ": a resource has no id");
            // Only "shared" shares; an unknown mode is the stricter one.
            request.exclusive = string_of(item, "mode") != "shared";
            request.scope = string_of(item, "scope");
            const auto same = std::find_if(node.resources.begin(), node.resources.end(),
                                           [&](const LeaseRequest& other) { return other.id == request.id; });
            if (same == node.resources.end()) node.resources.push_back(request);
            else same->exclusive = same->exclusive || request.exclusive;
        }
    }
    node.isolation_declared = string_of(raw, "isolation") == "declared";
    node.predictability = normalized_predictability(string_of(raw, "predictability"));
    const auto cost = raw.find("cost");
    if (cost != raw.end() && cost->is_object()) {
        node.cpu = number_of(*cost, "cpu", 1);
        node.ram_mb = number_of(*cost, "ramMb", 0);
    }
    return node;
}

template <typename Container>
void push_unique(Container& out, const std::string& value) {
    if (std::find(out.begin(), out.end(), value) == out.end()) out.push_back(value);
}

} // namespace

ParsedPlan parse_execution_plan(const Json& plan) {
    if (!plan.is_object()) throw PlanError("plan_invalid", "the execution plan must be an object");
    const std::string schema = string_of(plan, "schema");
    if (schema != PLAN_SCHEMA)
        throw PlanError("schema_unsupported", "execution plan schema '" + schema + "' is not " + PLAN_SCHEMA);
    ParsedPlan out;
    out.execution_plan_id = string_of(plan, "executionPlanId");
    out.plan_digest = string_of(plan, "planDigest");
    if (out.execution_plan_id.empty()) throw PlanError("plan_invalid", "the execution plan has no executionPlanId");
    if (out.plan_digest.empty()) throw PlanError("plan_invalid", "the execution plan has no planDigest");
    const auto nodes = plan.find("nodes");
    if (nodes == plan.end() || !nodes->is_array()) throw PlanError("plan_invalid", "the execution plan has no nodes array");

    std::map<std::string, std::size_t> by_id;
    std::set<long long> orders;
    for (const Json& raw : *nodes) {
        PlanNode node = parse_node(raw);
        if (by_id.count(node.id) != 0) throw PlanError("plan_duplicate_id", "node id " + node.id + " appears twice");
        if (!orders.insert(node.order).second)
            throw PlanError("plan_invalid", "node " + node.id + ": order " + std::to_string(node.order) + " appears twice");
        by_id[node.id] = out.nodes.size();
        out.nodes.push_back(std::move(node));
    }
    std::sort(out.nodes.begin(), out.nodes.end(), [](const PlanNode& left, const PlanNode& right) { return left.order < right.order; });
    by_id.clear();
    for (std::size_t index = 0; index < out.nodes.size(); index += 1) by_id[out.nodes[index].id] = index;

    std::map<std::string, std::string> cleanup_by_setup;
    for (const PlanNode& node : out.nodes) {
        for (const std::string& required : node.requires_ids) {
            if (by_id.count(required) == 0)
                throw PlanError("plan_unknown_requirement", "node " + node.id + " requires unknown node " + required);
            if (required == node.id) throw PlanError("plan_cycle", "node " + node.id + " requires itself");
        }
        if (!node.cleanup_of) continue;
        const auto setup = by_id.find(*node.cleanup_of);
        if (setup == by_id.end())
            throw PlanError("plan_unknown_requirement", "node " + node.id + " cleans up unknown node " + *node.cleanup_of);
        if (out.nodes[setup->second].role != "setup")
            throw PlanError("plan_invalid_role", "node " + node.id + ": cleanupOf " + *node.cleanup_of + " is not a setup");
        if (!cleanup_by_setup.emplace(*node.cleanup_of, node.id).second)
            throw PlanError("plan_invalid_role", "setup " + *node.cleanup_of + " has two cleanups");
    }

    // Cycles over `requires` (the cleanup ordering is checked by the scheduler, which knows the groups).
    std::vector<int> pending(out.nodes.size(), 0);
    std::vector<std::vector<std::size_t>> dependents(out.nodes.size());
    for (std::size_t index = 0; index < out.nodes.size(); index += 1)
        for (const std::string& required : out.nodes[index].requires_ids) {
            pending[index] += 1;
            dependents[by_id[required]].push_back(index);
        }
    std::vector<std::size_t> open;
    for (std::size_t index = 0; index < out.nodes.size(); index += 1)
        if (pending[index] == 0) open.push_back(index);
    std::size_t visited = 0;
    while (!open.empty()) {
        const std::size_t index = open.back();
        open.pop_back();
        visited += 1;
        for (const std::size_t dependent : dependents[index])
            if (--pending[dependent] == 0) open.push_back(dependent);
    }
    if (visited != out.nodes.size()) {
        std::string cycle;
        for (std::size_t index = 0; index < out.nodes.size(); index += 1)
            if (pending[index] > 0) cycle += (cycle.empty() ? "" : ", ") + out.nodes[index].id;
        throw PlanError("plan_cycle", "requires form a cycle among: " + cycle);
    }
    return out;
}

// --- InProcessLeaseTable ----------------------------------------------------------------------

bool InProcessLeaseTable::try_acquire(const std::string& holder, const std::vector<LeaseRequest>& requests) {
    if (requests.empty()) return true;
    const auto existing = waiters_.find(holder);
    const long long sequence = existing == waiters_.end() ? next_sequence_ : existing->second.sequence;
    std::set<std::string> waits_on;
    std::set<std::string> blocked_by;
    for (const LeaseRequest& request : requests) {
        const auto held = holds_.find(request.id);
        if (held != holds_.end())
            for (const Hold& hold : held->second)
                if (hold.holder != holder && (hold.exclusive || request.exclusive)) {
                    waits_on.insert(request.id);
                    blocked_by.insert(hold.holder);
                }
        for (const auto& [name, waiter] : waiters_) {
            if (name == holder || waiter.sequence >= sequence || waiter.waits_on.count(request.id) == 0) continue;
            const auto theirs = std::find_if(waiter.requests.begin(), waiter.requests.end(),
                                             [&](const LeaseRequest& other) { return other.id == request.id; });
            const bool their_exclusive = theirs == waiter.requests.end() || theirs->exclusive;
            if (their_exclusive || request.exclusive) {
                waits_on.insert(request.id);
                blocked_by.insert(name);
            }
        }
    }
    if (waits_on.empty()) {
        for (const LeaseRequest& request : requests) holds_[request.id].push_back({holder, request.exclusive});
        if (existing != waiters_.end()) waiters_.erase(existing);
        return true;
    }
    Waiter& waiter = waiters_[holder];
    if (existing == waiters_.end()) waiter.sequence = next_sequence_++;
    waiter.requests = requests;
    waiter.waits_on = std::move(waits_on);
    waiter.blocked_by = std::move(blocked_by);
    return false;
}

void InProcessLeaseTable::release(const std::string& holder) {
    for (auto held = holds_.begin(); held != holds_.end();) {
        auto& list = held->second;
        list.erase(std::remove_if(list.begin(), list.end(), [&](const Hold& hold) { return hold.holder == holder; }), list.end());
        held = list.empty() ? holds_.erase(held) : std::next(held);
    }
    waiters_.erase(holder);
}

std::vector<std::string> InProcessLeaseTable::blockers(const std::string& holder) const {
    const auto found = waiters_.find(holder);
    if (found == waiters_.end()) return {};
    return {found->second.blocked_by.begin(), found->second.blocked_by.end()};
}

// --- PlanScheduler ------------------------------------------------------------------------------

std::string prediction_reason_class(const std::string& reason) { return reason.substr(0, reason.find(':')); }

PlanScheduler::PlanScheduler(ParsedPlan plan, PlanCapacity capacity, LeaseTable& leases)
    : plan_(std::move(plan)), capacity_(capacity), global_(leases) {
    if (capacity_.max_parallel < 1) capacity_.max_parallel = 1;
    const std::size_t count = plan_.nodes.size();
    slots_.resize(count);
    for (std::size_t index = 0; index < count; index += 1) index_[plan_.nodes[index].id] = index;

    // ancestors[i]: every node i needs, through `requires` (a cleanup also needs its setup).
    std::vector<std::set<std::size_t>> ancestors(count);
    std::vector<int> mark(count, 0);
    const std::function<void(std::size_t)> visit = [&](std::size_t index) {
        if (mark[index] != 0) return;
        mark[index] = 1;
        std::vector<std::string> needs = plan_.nodes[index].requires_ids;
        if (plan_.nodes[index].cleanup_of) needs.push_back(*plan_.nodes[index].cleanup_of);
        for (const std::string& needed : needs) {
            const std::size_t other = index_.at(needed);
            if (other == index) continue;
            if (mark[other] == 1) throw PlanError("plan_cycle", "node " + plan_.nodes[index].id + " and " + needed + " need each other");
            visit(other);
            ancestors[index].insert(other);
            ancestors[index].insert(ancestors[other].begin(), ancestors[other].end());
        }
        mark[index] = 2;
    };
    for (std::size_t index = 0; index < count; index += 1) visit(index);

    // Groups: a setup's members are the nodes that need it, without its own cleanup.
    for (std::size_t index = 0; index < count; index += 1)
        if (plan_.nodes[index].cleanup_of) slots_[index_.at(*plan_.nodes[index].cleanup_of)].cleanup = index;
    for (std::size_t setup = 0; setup < count; setup += 1) {
        if (plan_.nodes[setup].role != "setup") continue;
        for (std::size_t index = 0; index < count; index += 1)
            if (index != slots_[setup].cleanup && ancestors[index].count(setup) != 0) slots_[setup].members.insert(index);
        if (slots_[setup].cleanup)
            for (const std::size_t member : slots_[setup].members)
                if (ancestors[member].count(*slots_[setup].cleanup) != 0)
                    throw PlanError("plan_cycle", "node " + plan_.nodes[member].id + " needs the cleanup " +
                                                      plan_.nodes[*slots_[setup].cleanup].id + " of its own setup");
    }

    // Where each request is arbitrated: a resource an ancestor setup holds is inside that setup's group.
    for (std::size_t index = 0; index < count; index += 1) {
        const PlanNode& node = plan_.nodes[index];
        for (const LeaseRequest& request : node.resources) {
            std::vector<std::size_t> covering;
            bool covering_all_shared = true;
            for (const std::size_t ancestor : ancestors[index]) {
                const PlanNode& other = plan_.nodes[ancestor];
                if (other.role != "setup") continue;
                for (const LeaseRequest& held : other.resources)
                    if (held.id == request.id) {
                        covering.push_back(ancestor);
                        covering_all_shared = covering_all_shared && !held.exclusive;
                    }
            }
            if (covering.empty()) {
                slots_[index].requests_by_table[""].push_back(request);
                continue;
            }
            if (covering_all_shared) {
                if (request.exclusive)
                    throw PlanError("plan_invalid", "node " + node.id + " asks for " + request.id +
                                                        " exclusively inside a setup that holds it shared");
                continue; // already held shared for the whole group
            }
            std::optional<std::size_t> innermost;
            for (const std::size_t candidate : covering) {
                bool inside_all = true;
                for (const std::size_t other : covering)
                    if (other != candidate && ancestors[candidate].count(other) == 0) inside_all = false;
                if (inside_all) innermost = candidate;
            }
            if (!innermost)
                throw PlanError("plan_invalid", "node " + node.id + " needs two unrelated setups that both hold " + request.id);
            const PlanNode& owner = plan_.nodes[*innermost];
            const auto held = std::find_if(owner.resources.begin(), owner.resources.end(),
                                           [&](const LeaseRequest& other) { return other.id == request.id; });
            if (!held->exclusive) {
                if (request.exclusive)
                    throw PlanError("plan_invalid", "node " + node.id + " asks for " + request.id +
                                                        " exclusively inside setup " + owner.id + " that holds it shared");
                continue;
            }
            slots_[index].requests_by_table[owner.id].push_back(request);
        }
    }
    settle();
}

std::size_t PlanScheduler::index_of(const std::string& node_id) const {
    const auto found = index_.find(node_id);
    if (found == index_.end()) throw std::invalid_argument("plan scheduler: unknown node " + node_id);
    return found->second;
}

bool PlanScheduler::succeeded(std::size_t index) const {
    const Slot& slot = slots_[index];
    return slot.state == PlanNodeState::terminal && slot.termination == "exited" && slot.exit_code && *slot.exit_code == 0;
}

std::string PlanScheduler::holder_of(std::size_t index) const { return plan_.execution_plan_id + "/" + plan_.nodes[index].id; }

LeaseTable& PlanScheduler::table(const std::string& name) {
    if (name.empty()) return global_;
    return group_tables_[name];
}

bool PlanScheduler::ready(std::size_t index) const {
    const Slot& slot = slots_[index];
    if (slot.state != PlanNodeState::queued && slot.state != PlanNodeState::waiting_resource) return false;
    const PlanNode& node = plan_.nodes[index];
    if (node.role == "cleanup") {
        const std::size_t setup = index_.at(*node.cleanup_of);
        if (!terminal(setup)) return false;
        for (const std::size_t member : slots_[setup].members)
            if (!terminal(member)) return false;
        for (const std::string& required : node.requires_ids)
            if (!terminal(index_.at(required))) return false;
        return true;
    }
    for (const std::string& required : node.requires_ids)
        if (!succeeded(index_.at(required))) return false;
    return true;
}

bool PlanScheduler::fits(std::size_t index, int running, double cpu, double ram_mb) const {
    if (running == 0) return true; // a node larger than the whole capacity still runs, alone
    if (running >= capacity_.max_parallel) return false;
    const PlanNode& node = plan_.nodes[index];
    if (capacity_.cpu > 0 && cpu + node.cpu > capacity_.cpu) return false;
    if (capacity_.ram_mb > 0 && ram_mb + node.ram_mb > capacity_.ram_mb) return false;
    return true;
}

bool PlanScheduler::acquire(std::size_t index) {
    Slot& slot = slots_[index];
    const std::string holder = holder_of(index);
    std::vector<std::string> granted;
    for (const auto& [name, requests] : slot.requests_by_table) {
        if (table(name).try_acquire(holder, requests)) {
            granted.push_back(name);
            continue;
        }
        // All or nothing: give back what the other tables granted; the refused one keeps this node's place.
        for (const std::string& other : granted) table(other).release(holder);
        return false;
    }
    if (plan_.nodes[index].role == "setup") slot.group_open = true;
    return true;
}

void PlanScheduler::release_node(std::size_t index) {
    const std::string holder = holder_of(index);
    for (const auto& [name, requests] : slots_[index].requests_by_table) table(name).release(holder);
    slots_[index].group_open = false;
}

void PlanScheduler::finish(std::size_t index, const std::string& termination, std::optional<int> exit_code,
                           std::vector<std::string> blocked_by) {
    Slot& slot = slots_[index];
    const bool held = slot.state == PlanNodeState::running;
    slot.state = PlanNodeState::terminal;
    slot.termination = termination;
    slot.exit_code = termination == "exited" ? exit_code : std::nullopt;
    slot.blocked_by = std::move(blocked_by);
    // A setup that ran keeps its leases until its group closes (settle); a node that never ran only waited.
    if (!(held && plan_.nodes[index].role == "setup" && slot.group_open)) release_node(index);
}

std::vector<std::string> PlanScheduler::root_causes(std::size_t index) const {
    std::vector<std::string> out;
    for (const PlanNode& node : plan_.nodes) {
        const std::size_t other = index_.at(node.id);
        const auto& needs = plan_.nodes[index].requires_ids;
        if (std::find(needs.begin(), needs.end(), node.id) == needs.end()) continue;
        if (!terminal(other) || succeeded(other)) continue;
        if (slots_[other].termination == "not_started" && !slots_[other].blocked_by.empty()) {
            for (const std::string& cause : slots_[other].blocked_by) push_unique(out, cause);
        } else {
            push_unique(out, node.id);
        }
    }
    return out;
}

void PlanScheduler::settle() {
    bool changed = true;
    while (changed) {
        changed = false;
        for (std::size_t index = 0; index < slots_.size(); index += 1) {
            Slot& slot = slots_[index];
            const PlanNode& node = plan_.nodes[index];
            if (slot.state == PlanNodeState::queued || slot.state == PlanNodeState::waiting_resource) {
                if (node.role == "cleanup") {
                    const std::size_t setup = index_.at(*node.cleanup_of);
                    const bool ran = slots_[setup].started && slots_[setup].termination != "launch_failed";
                    if (terminal(setup) && !ran) {
                        finish(index, "not_started", std::nullopt, {plan_.nodes[setup].id});
                        changed = true;
                    }
                    continue;
                }
                bool blocked = false;
                bool by_cancel = true;
                for (const std::string& required : node.requires_ids) {
                    const std::size_t other = index_.at(required);
                    if (!terminal(other) || succeeded(other)) continue;
                    blocked = true;
                    by_cancel = by_cancel && slots_[other].termination == "cancelled";
                }
                if (blocked) {
                    if (by_cancel) finish(index, "cancelled", std::nullopt, {});
                    else finish(index, "not_started", std::nullopt, root_causes(index));
                    changed = true;
                }
                continue;
            }
            if (slot.state == PlanNodeState::terminal && slot.group_open) {
                bool closed = true;
                if (slot.cleanup) closed = terminal(*slot.cleanup);
                for (const std::size_t member : slot.members) closed = closed && terminal(member);
                if (closed) {
                    release_node(index);
                    changed = true;
                }
            }
        }
    }
}

std::vector<std::string> PlanScheduler::start_candidates() {
    std::vector<std::string> out;
    int running = 0;
    double cpu = 0;
    double ram_mb = 0;
    for (std::size_t index = 0; index < slots_.size(); index += 1) {
        if (slots_[index].state != PlanNodeState::running) continue;
        if (!plan_.nodes[index].isolation_declared) return out; // it runs alone
        running += 1;
        cpu += plan_.nodes[index].cpu;
        ram_mb += plan_.nodes[index].ram_mb;
    }
    bool earlier_unfinished = false;
    for (std::size_t index = 0; index < slots_.size(); index += 1) {
        const bool first_unfinished = !earlier_unfinished;
        if (slots_[index].state != PlanNodeState::terminal) earlier_unfinished = true;
        if (!ready(index)) continue;
        Slot& slot = slots_[index];
        const PlanNode& node = plan_.nodes[index];
        if (!node.isolation_declared) {
            // While it waits for a lease it holds nobody back (the holder may be a group whose members
            // are behind it).
            if (!acquire(index)) {
                slot.state = PlanNodeState::waiting_resource;
                continue;
            }
            if (running == 0) {
                slot.state = PlanNodeState::running;
                out.push_back(node.id);
                break; // it runs alone
            }
            release_node(index);
            slot.state = PlanNodeState::queued;
            // Nodes ahead of it still have to finish, so it could not run yet anyway: the ones behind
            // may use that time. Once it is the first unfinished node, nothing new starts until it ran,
            // so it waits for the running nodes to end and no longer.
            if (first_unfinished) break;
            continue;
        }
        if (running >= capacity_.max_parallel) break;
        if (!fits(index, running, cpu, ram_mb)) {
            slot.state = PlanNodeState::queued;
            continue;
        }
        if (!acquire(index)) {
            slot.state = PlanNodeState::waiting_resource;
            continue;
        }
        slot.state = PlanNodeState::running;
        running += 1;
        cpu += node.cpu;
        ram_mb += node.ram_mb;
        out.push_back(node.id);
    }
    return out;
}

void PlanScheduler::on_started(const std::string& node_id) {
    Slot& slot = slots_[index_of(node_id)];
    if (slot.state != PlanNodeState::running) throw std::logic_error("plan scheduler: " + node_id + " was not handed out to start");
    slot.started = true;
}

void PlanScheduler::on_finished(const std::string& node_id, const std::string& termination, std::optional<int> exit_code) {
    const std::size_t index = index_of(node_id);
    if (slots_[index].state != PlanNodeState::running) throw std::logic_error("plan scheduler: " + node_id + " is not running");
    finish(index, termination, exit_code, {});
    settle();
}

void PlanScheduler::cancel() {
    if (cancelled_) return;
    cancelled_ = true;
    for (std::size_t index = 0; index < slots_.size(); index += 1) {
        const PlanNodeState state = slots_[index].state;
        if (plan_.nodes[index].role == "cleanup") continue;
        if (state == PlanNodeState::queued || state == PlanNodeState::waiting_resource) finish(index, "cancelled", std::nullopt, {});
    }
    settle();
}

std::vector<std::string> PlanScheduler::nodes_to_stop() const {
    std::vector<std::string> out;
    if (!cancelled_) return out;
    for (std::size_t index = 0; index < slots_.size(); index += 1)
        if (slots_[index].state == PlanNodeState::running && plan_.nodes[index].role != "cleanup") out.push_back(plan_.nodes[index].id);
    return out;
}

bool PlanScheduler::done() const {
    for (std::size_t index = 0; index < slots_.size(); index += 1)
        if (!terminal(index)) return false;
    return true;
}

int PlanScheduler::running_count() const {
    int count = 0;
    for (const Slot& slot : slots_) count += slot.state == PlanNodeState::running ? 1 : 0;
    return count;
}

bool PlanScheduler::stalled() const { return running_count() == 0 && !done(); }

void PlanScheduler::fail_stalled() {
    if (!stalled()) return;
    for (std::size_t index = 0; index < slots_.size(); index += 1) {
        if (!ready(index)) continue;
        const std::string holder = holder_of(index);
        const std::string prefix = plan_.execution_plan_id + "/";
        std::vector<std::string> causes;
        for (const auto& [name, requests] : slots_[index].requests_by_table)
            for (const std::string& blocker : table(name).blockers(holder))
                push_unique(causes, blocker.compare(0, prefix.size(), prefix) == 0 ? blocker.substr(prefix.size()) : blocker);
        finish(index, "not_started", std::nullopt, std::move(causes));
        settle();
        return;
    }
}

PlanPrediction PlanScheduler::prediction() const {
    std::optional<std::size_t> failed;
    for (std::size_t index = 0; index < slots_.size(); index += 1) {
        if (plan_.nodes[index].role == "cleanup" || !terminal(index) || succeeded(index)) continue;
        if (slots_[index].termination == "cancelled") continue;
        // Name the node that failed itself, not one that was only blocked by it.
        if (!failed || (slots_[*failed].termination == "not_started" && slots_[index].termination != "not_started")) failed = index;
    }
    if (failed) return {"hold", "node_failed:" + plan_.nodes[*failed].id};
    int uncertain = 0;
    int stable = 0;
    bool cancelled_node = false;
    bool unfinished = false;
    for (std::size_t index = 0; index < slots_.size(); index += 1) {
        const PlanNode& node = plan_.nodes[index];
        if (node.role == "cleanup") continue;
        if (terminal(index)) {
            cancelled_node = cancelled_node || slots_[index].termination == "cancelled";
            continue;
        }
        unfinished = true;
        if (node.role != "test") continue;
        if (node.predictability == "failing") return {"hold", "remaining_failing:" + node.id};
        if (node.predictability == "stable") stable += 1;
        else uncertain += 1;
    }
    if (cancelled_node) return {"uncertain", "cancelled"};
    if (uncertain > 0) return {"uncertain", "remaining_uncertain:" + std::to_string(uncertain)};
    if (unfinished) return {"continue", "remaining_stable:" + std::to_string(stable)};
    return {"continue", "all_passed"};
}

PlanNodeView PlanScheduler::node(const std::string& node_id) const {
    const std::size_t index = index_of(node_id);
    const Slot& slot = slots_[index];
    const PlanNode& node = plan_.nodes[index];
    PlanNodeView view;
    view.id = node.id;
    view.order = node.order;
    view.role = node.role;
    view.predictability = node.predictability;
    view.state = slot.state;
    view.started = slot.started;
    view.termination = slot.termination;
    view.exit_code = slot.exit_code;
    view.blocked_by = slot.blocked_by;
    return view;
}

std::vector<std::string> PlanScheduler::prerequisites(const std::string& node_id) const {
    const std::size_t index = index_of(node_id);
    std::vector<std::string> out = plan_.nodes[index].requires_ids;
    if (plan_.nodes[index].cleanup_of) {
        const std::size_t setup = index_.at(*plan_.nodes[index].cleanup_of);
        push_unique(out, plan_.nodes[setup].id);
        for (const std::size_t member : slots_[setup].members) push_unique(out, plan_.nodes[member].id);
    }
    return out;
}

std::vector<PlanNodeView> PlanScheduler::nodes() const {
    std::vector<PlanNodeView> out;
    for (const PlanNode& node : plan_.nodes) out.push_back(this->node(node.id));
    return out;
}

} // namespace revisor::worker
