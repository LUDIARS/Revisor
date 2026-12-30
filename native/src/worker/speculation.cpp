// Domain: runtime-execution
// One private runner pool across PRs. No runner is started by a plan or by a queue record.
#include "worker/speculative_contract.hpp"

#include "cli/file_lock.hpp"
#include "common/js_date.hpp"
#include "lapilli/fs.hpp"
#include "lapilli/process.hpp"

#include <algorithm>
#include <chrono>
#include <thread>
#include <utility>

namespace revisor::worker {
namespace {
using namespace speculative;
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;
namespace fs = std::filesystem;

bool invalid(const Json& row) {
    const auto& state = row.at("state");
    return state == "failed" || state == "cancelled" || state == "timed_out" ||
           state == "superseded" || state == "quarantined";
}

// Predecessors always predate their followers. Keep invalidation and the generation swap in one write.
void invalidate_followers(Json& rows) {
    for (auto& row : rows) {
        if (invalid(row)) continue;
        for (const auto& dep : row.at("dependsOn")) {
            const auto& prior = rows.at(dep.get<std::string>());
            if (!invalid(prior) && !prior.contains("earlyFailure")) continue;
            row["state"] = "cancelled";
            row["cause"] = dep;
            row["replan"] = true;
            break;
        }
    }
}

bool conflict(const Json& first, const Json& second) {
    if (first.at("exclusive") == true || second.at("exclusive") == true) return true;
    const auto& other = second.at("resources");
    for (const auto& [id, write] : first.at("resources").items())
        if (other.contains(id) && (write == true || other.at(id) == true)) return true;
    return false;
}

bool available(const Json& rows, const std::string& key, const Json& limits) {
    const auto& mine = rows.at(key).at("claim");
    double cpu = mine.at("cpu").get<double>();
    double ram = mine.at("ramMb").get<double>();
    int slots = mine.at("maxParallel").get<int>();
    bool earlier = true;
    for (const auto& [id, row] : rows.items()) {
        if (id == key) {
            earlier = false;
            continue;
        }
        // Waiting is FIFO across plans. Individual nodes keep Augur's order.
        if (earlier && row.at("state") == "queued") return false;
        if (row.at("held") != true) continue;
        const auto& other = row.at("claim");
        if (conflict(mine, other)) return false;
        cpu += other.at("cpu").get<double>();
        ram += other.at("ramMb").get<double>();
        slots += other.at("maxParallel").get<int>();
    }
    return slots <= limits.at("maxParallel").get<int>() && cpu <= limits.at("cpu").get<double>() &&
           ram <= limits.at("ramMb").get<double>();
}

struct Pool {
    Path root;
    Json limits;
    std::string key;
    std::string lane;
    std::string owner_id;
    std::string owner(const std::string& id) const { return lapilli::fs::to_utf8(root / id); }

    Json snapshot() const { return read(root / "queue.json"); }

    // A crashed owner may have left a descendant alive. A missing PID is not a release receipt.
    void update(const std::function<void(Json&)>& change) const {
        const auto file = root / "queue.json";
        cli::with_file_lock(lapilli::fs::to_utf8(file), [&] {
            require(read(root / "limits.json") == limits, "runner policy changed");
            Json rows = fs::exists(file) ? snapshot() : Json::object();
            require(rows.is_object(), "unreadable queue");
            const auto before = rows;
            for (auto& row : rows) {
                if (row.at("state") == "awaiting_seal" && js::now_millis() >= row.at("deadlineMs").get<long long>()) {
                    row["state"] = "timed_out";
                    row["cause"] = "seal_deadline";
                    row["replan"] = true;
                }
                if ((row.at("held") == true || row.at("state") == "queued") &&
                    !cli::is_lock_held(owner(row.at("owner").get<std::string>()))) {
                    row["state"] = row.at("held") == true ? "quarantined" : "cancelled";
                    row["cause"] = "owner_lost";
                    row["replan"] = true;
                }
            }
            invalidate_followers(rows);
            change(rows);
            invalidate_followers(rows);
            if (rows != before || !fs::exists(file)) {
                const auto bytes = lapilli::json::stringify(rows);
                require(bytes.size() <= (16u << 20), "queue needs maintenance");
                lapilli::fs::write_file_atomic(file, bytes);
            }
        }, "plan-run", 400ms);
    }
};

struct Owner {
    std::function<void()> release;
    ~Owner() { if (release) release(); }
};

Json reply(const Pool& pool, const Json& row) {
    return Json{{"run", pool.key}, {"generation", row.at("generation")}, {"executionPlanId", row.at("executionPlanId")},
                {"verification", row.at("state")}, {"replan", row.value("replan", false)},
                {"cause", row.value("cause", "")}, {"publishable", false}};
}

Json enqueue(const Pool& pool, const Json& plan, const Json& ticket, const Json& claim, bool& duplicate) {
    Json result;
    pool.update([&](Json& rows) {
        Json* previous = nullptr;
        std::string last;
        for (auto& [id, row] : rows.items()) {
            if (row.at("lane") != pool.lane) continue;
            require(row.at("generation") <= ticket.at("generation"), "obsolete generation");
            if (row.at("generation") == ticket.at("generation"))
                require(id == pool.key, "conflicting generation");
            previous = &row;
            last = id;
        }
        if (rows.contains(pool.key)) {
            duplicate = true;
            result = reply(pool, rows.at(pool.key));
            return;
        }
        int attempt = 1;
        if (previous != nullptr) {
            if (previous->at("planDigest") == plan.at("planDigest") && invalid(*previous) &&
                previous->at("state") != "cancelled") {
                require(ticket.value("retryOf", "") == last, "retry must name failed attempt");
                attempt = previous->at("attempt").get<int>() + 1;
                require(attempt <= 3, "retry limit");
            } else {
                require(!ticket.contains("retryOf"), "unrelated retry");
            }
            if (!invalid(*previous)) (*previous)["state"] = "superseded";
            invalidate_followers(rows);
        } else {
            require(!ticket.contains("retryOf"), "unknown retry");
        }
        for (const auto& parent : ticket.at("dependsOn")) {
            const auto& row = rows.at(parent.get<std::string>());
            require(!invalid(row) && !row.contains("earlyFailure"), "invalid predecessor");
        }
        Json row{{"owner", pool.owner_id}, {"lane", pool.lane}, {"generation", ticket.at("generation")}, {"attempt", attempt},
                 {"planDigest", plan.at("planDigest")}, {"executionPlanId", plan.at("executionPlanId")},
                 {"subject", plan.at("subject")}, {"dependsOn", ticket.at("dependsOn")}, {"held", false},
                 {"claim", claim}, {"state", "queued"}, {"deadlineMs", js::now_millis() + ticket.at("timeoutMs").get<long long>()}, {"acceptedAt", js::iso_now()}};
        rows[pool.key] = row;
        result = reply(pool, row);
    });
    return result;
}

Json reconcile(const Pool& pool, const Json& plan, const Json& seal) {
    Json result;
    pool.update([&](Json& rows) {
        auto& row = rows.at(pool.key);
        if (row.contains("sealDigest")) {
            require(row.at("sealDigest") == digest(seal) && row.at("state") != "superseded", "conflicting seal");
        } else {
            require(row.at("state") == "awaiting_seal", "not a completed current execution");
            const bool ok = all_passed(plan, seal, row);
            row["state"] = ok ? "passed" : "failed";
            row["sealDigest"] = digest(seal);
            row["replan"] = !ok;
            if (!ok) row["cause"] = "augur_result";
        }
        result = reply(pool, row);
    });
    return result;
}

bool inside(const Path& root, const Path& path) {
    const auto rel = fs::weakly_canonical(path).lexically_relative(fs::canonical(root));
    return !rel.empty() && *rel.begin() != "..";
}

void record_result(Json& row, const Json& summary, const Json& runs, const Json& plan, bool expired) {
    row["finishedAt"] = js::iso_now();
    row["nodeRuns"] = runs;
    row["held"] = false;
    bool failed = false;
    for (const auto& node : summary.at("nodes")) {
        if (node.at("termination") == "exited" && node.at("exitCode") == 0 && !node.contains("detail")) continue;
        failed = true;
        if (node.at("role") == "cleanup" && node.at("termination") != "not_started") row["held"] = true;
        if (!row.contains("cause") && node.at("termination") != "not_started" && node.at("termination") != "cancelled") {
            row["cause"] = node.at("nodeId");
            row["failure"] = node;
            for (const auto& raw : plan.at("nodes"))
                if (raw.at("nodeId") == node.at("nodeId")) row["failedTestIds"] = raw.at("testIds");
        }
    }
    if (row.at("held") == true) row["state"] = "quarantined";
    if (invalid(row)) {
        row["replan"] = true;
        return;
    }
    if (expired) {
        row["state"] = "timed_out";
        row["cause"] = "execution_deadline";
    } else if (summary.at("cancelled") == true) row["state"] = "cancelled";
    else row["state"] = failed ? "failed" : "awaiting_seal";
    row["replan"] = invalid(row);
}

} // namespace

Json run_speculative(const Json& plan, PlanRunOptions options, const Speculation& request,
                     const std::function<void(const Json&)>& decision) {
    const auto began = Clock::now();
    const auto& ticket = request.ticket;
    require(!inside(options.worktree, request.pool) && !inside(options.worktree, options.outcomes), "use private runner storage");
    const auto limits = read(request.pool / "limits.json");
    Json claim = reservation(plan, ticket, limits, options);
    const auto workspace = digest(lapilli::fs::to_utf8(fs::canonical(options.worktree)));
    claim["resources"]["worktree-" + workspace] = true;
    Pool pool{request.pool, limits, digest(ticket),
              digest(Json::array({ticket.at("repository"), ticket.at("reviewId"), ticket.at("series")})), cli::new_random_uuid()};
    claim["resources"]["series-" + pool.lane] = true;
    const auto deadline = began + std::chrono::milliseconds(ticket.at("timeoutMs").get<long long>());
    // Do not let launch.envAllow expand the runner's credentials. No remote bus or stop command.
    const auto inherited = lapilli::process::current_environment();
    options.environment.emplace();
    for (const auto* name : {"PATH", "Path", "SYSTEMROOT", "SystemRoot", "PATHEXT", "TMP", "TEMP", "CI"})
        if (const auto value = lapilli::process::env_get(inherited, name))
            options.environment->emplace_back(name, *value);
    check_checkout(plan, options.worktree);
    if (!request.seal.is_null()) return reconcile(pool, plan, request.seal);
    if (fs::exists(options.outcomes))
        require(fs::exists(pool.root / "queue.json") && pool.snapshot().contains(pool.key), "outcome directory in use");

    InProcessLeaseTable leases;
    PlanScheduler initial(parse_execution_plan(plan), options.capacity, leases);
    const auto prediction = initial.prediction();
    Owner owner{cli::try_acquire_lock(pool.owner(pool.owner_id), "plan-run owner")};
    if (!owner.release) {
        return Json{{"run", pool.key}, {"verification", "duplicate_pending"}, {"publishable", false}};
    }
    bool duplicate = false;
    auto result = enqueue(pool, plan, ticket, claim, duplicate);
    if (duplicate) {
        result["duplicate"] = true;
        return result;
    }
    result["prediction"] = prediction.verdict;
    result["reason"] = prediction.reason;
    result["state"] = "pending";
    decision(result);

    bool started = false;
    while (!started) {
        pool.update([&](Json& rows) {
            auto& row = rows.at(pool.key);
            if (!invalid(row) && options.cancel && options.cancel->load()) {
                row["state"] = "cancelled";
                row["cause"] = "runner_stop";
                row["replan"] = true;
            }
            if (!invalid(row) && Clock::now() >= deadline) {
                row["state"] = "timed_out";
                row["cause"] = "queue_deadline";
                row["replan"] = true;
            }
            if (invalid(row)) result = reply(pool, row);
            else if (available(rows, pool.key, limits)) {
                row["held"] = true;
                row["state"] = "running";
                started = true;
            }
        });
        if (result.at("verification") != "queued") return result;
        if (!started) std::this_thread::sleep_for(25ms);
    }
    require(fs::create_directories(options.outcomes), "outcomes must be a fresh directory");
    bool expired = false;
    bool reported = false;
    options.stop_requested = [&](const PlanScheduler& scheduler) {
        // Stop speculative followers as soon as there is a real failing node.
        // Keep running unrelated mandatory tests and cleanup in this plan.
        if (!reported) {
            const auto note = scheduler.prediction();
            if (note.reason.starts_with("node_failed:")) {
                pool.update([&](Json& rows) { rows.at(pool.key)["earlyFailure"] = note.reason; });
                reported = true;
            }
        }
        expired = expired || Clock::now() >= deadline;
        return expired || read(pool.root / "limits.json") != limits || invalid(pool.snapshot().at(pool.key));
    };
    const Json summary = run_execution_plan(plan, options);
    const auto runs = evidence(plan, summary, options);
    check_checkout(plan, options.worktree);
    pool.update([&](Json& rows) {
        auto& row = rows.at(pool.key);
        record_result(row, summary, runs, plan, expired || Clock::now() >= deadline);
        result = reply(pool, row);
        if (row.contains("failedTestIds")) result["failedTestIds"] = row.at("failedTestIds");
    });
    result["summary"] = summary;
    result["selectedBy"] = plan.at("selectedBy");
    return result;
}

} // namespace revisor::worker
