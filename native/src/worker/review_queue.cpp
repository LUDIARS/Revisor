// Domain: review-queue-scheduling
#include "worker/review_queue.hpp"

#include "cli/cloud_build.hpp"
#include "cli/file_lock.hpp"
#include "worker/plan_scheduler.hpp"
#include "worker/test_units.hpp"

#include <algorithm>
#include <cstdint>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace revisor::worker {
namespace {

using cli::cloud_build::digest_of;
using Time = std::int64_t;
constexpr Time lease_ms = 30000;
constexpr Time day = 86400000;

void require(bool ok) {
    if (!ok) throw std::invalid_argument("review queue: invalid, stale or over budget");
}

Time number(const Json& value, Time high, Time low = 1) {
    require(value.is_number_integer());
    const auto n = value.get<Time>();
    require(n >= low && n <= high);
    return n;
}

std::string label(const Json& value) {
    auto s = value.get<std::string>();
    require(!s.empty() && s.size() <= 96 &&
            s.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._:/-") == s.npos);
    return s;
}

void hex(const Json& value, std::size_t length = 64) {
    auto s = value.get<std::string>();
    require(s.size() == length && s.find_first_not_of("0123456789abcdef") == s.npos);
}

void validate(const Json& plan, const Json& cap) {
    require(plan.size() == 8);
    label(plan.at("repository"));
    number(plan.at("pr"), 2147483647);
    number(plan.at("generation"), 2147483647);
    for (auto key : {"head", "base"}) hex(plan.at(key), 40);
    hex(plan.at("policy"));
    number(plan.at("ttlMs"), 7 * day);
    const auto& checks = plan.at("checks");
    require(checks.is_array() && !checks.empty() && checks.size() <= kMaxBundleUnits);
    std::set<std::string> seen;
    // Require a topological list. A missing predecessor or a cycle cannot become runnable.
    for (const auto& c : checks) {
        require(c.size() == 11 && c.at("needs").is_array() && c.at("needs").size() <= checks.size());
        for (const auto& dep : c.at("needs")) require(seen.contains(label(dep)));
        require(seen.insert(label(c.at("id"))).second);
        label(c.at("version"));
        hex(c.at("inputs"));
        hex(c.at("environment"));
        require(c.at("lane") == "short" || c.at("lane") == "long");
        require(c.at("isolation") == "declared" || c.at("isolation") == "unknown");
        require(c.at("exclusive").is_array() && c.at("exclusive").size() <= 8);
        for (const auto& resource : c.at("exclusive")) label(resource);
        number(c.at("cpu"), cap.at("cpu").get<Time>());
        number(c.at("ramMiB"), cap.at("ramMiB").get<Time>());
        number(c.at("timeoutMs"), plan.at("ttlMs").get<Time>());
    }
}

bool held(const Json& job) {
    return job.at("state") == "offered" || job.at("state") == "running" || job.at("state") == "draining";
}

void stop(Json& run, const std::string& reason) {
    run["state"] = reason;
    for (auto& job : run.at("jobs")) {
        if (held(job)) job["state"] = "draining";
        else if (job.at("state") == "queued") job["state"] = "cancelled";
    }
}

void expire(Json& pool, Time now) {
    for (auto& run : pool.at("runs")) {
        if (run.at("state") != "active") continue;
        if (now >= run.at("deadline").get<Time>()) {
            stop(run, "expired");
            continue;
        }
        for (auto& j : run.at("jobs")) {
            if (!held(j) || j.at("state") == "draining") continue;
            if (now >= j.at("until").get<Time>()) {
                if (now >= j.at("deadline").get<Time>()) stop(run, "timeout");
                else j["state"] = "draining";
                j["reason"] = "lease-expired";
            }
        }
    }
}

std::string submit(Json& pool, const Json& plan, Time now) {
    validate(plan, pool.at("capacity"));
    auto& runs = pool.at("runs");
    const auto id = digest_of(plan);
    for (auto& old : runs) {
        const auto& prev = old.at("plan");
        if (prev.at("repository") != plan.at("repository") || prev.at("pr") != plan.at("pr")) continue;
        require(prev.at("generation") <= plan.at("generation"));
        if (prev.at("generation") == plan.at("generation")) {
            require(old.at("state") != "superseded" && old.at("id") == id);
            return id;
        }
        if (old.at("state") != "superseded") stop(old, "superseded");
    }
    require(runs.size() < 32);
    Json jobs = Json::object();
    for (const auto& check : plan.at("checks")) {
        jobs[label(check.at("id"))] = Json{{"state", "queued"}, {"attempt", 0}, {"seq", 0}};
    }
    runs[id] = Json{{"id", id}, {"plan", plan}, {"jobs", jobs}, {"state", "active"},
                    {"last", 0}, {"deadline", now + plan.at("ttlMs").get<Time>()}};
    return id;
}

std::vector<LeaseRequest> leases(const Json& check) {
    std::vector<LeaseRequest> requests{{"pool", check.at("isolation") != "declared", "host"}};
    for (const auto& resource : check.at("exclusive"))
        requests.push_back({"resource/" + label(resource), true, "host"});
    return requests;
}

struct Candidate {
    Json* run;
    const Json* check;
    bool other_lane;
    Time last;
};

// Oldest served review first, alternate lanes, preserve plan order within ties.
// A request short of slots, cpu or ram, or one that must run alone, drains the pool instead of starving.
// One that only waits for a named resource keeps its place on that resource; the free capacity goes to the
// next request, since holding it back would not release the resource any sooner.
Json claim(Json& pool, Time now) {
    auto& cap = pool.at("capacity");
    auto slots = cap.at("slots").get<int>();
    auto cpu = cap.at("cpu").get<Time>();
    auto ram = cap.at("ramMiB").get<Time>();
    InProcessLeaseTable table;
    std::vector<Candidate> ready;
    for (auto& run : pool.at("runs")) {
        auto& jobs = run.at("jobs");
        for (const auto& c : run.at("plan").at("checks")) {
            const auto& job = jobs.at(label(c.at("id")));
            if (held(job)) {
                --slots;
                cpu -= c.at("cpu").get<Time>();
                ram -= c.at("ramMiB").get<Time>();
                require(table.try_acquire(label(job.at("ticket")), leases(c)));
            } else if (run.at("state") == "active" && job.at("state") == "queued" &&
                       std::ranges::all_of(c.at("needs"), [&](const Json& dep) {
                           return jobs.at(label(dep)).at("state") == "exited-zero";
                       })) {
                ready.push_back({&run, &c, c.at("lane") != pool.at("next"), run.at("last").get<Time>()});
            }
        }
    }
    if (slots <= 0 || ready.empty()) return nullptr;
    std::ranges::stable_sort(ready, {}, [](const Candidate& c) {
        return std::pair{c.last, c.other_lane};
    });
    const auto ticket = cli::new_random_uuid();
    const Candidate* next = nullptr;
    for (std::size_t i = 0; i < ready.size() && !next; ++i) {
        const auto& check = *ready[i].check;
        if (cpu < check.at("cpu").get<Time>() || ram < check.at("ramMiB").get<Time>()) return nullptr;
        // A refused holder stays a waiter in the table, so a later request cannot take its resource.
        if (table.try_acquire(ticket + "/" + std::to_string(i), leases(check))) next = &ready[i];
        else if (check.at("isolation") != "declared") return nullptr;
    }
    if (!next) return nullptr;
    auto& run = *next->run;
    const auto& c = *next->check;
    const auto name = label(c.at("id"));
    auto& job = run.at("jobs").at(name);

    const auto cost = c.at("cpu").get<Time>() * c.at("timeoutMs").get<Time>();
    auto balance = pool.at("remainingCpuMs").get<Time>();
    if (cost > balance) {
        stop(run, "budget");
        return Json{{"blocked", run.at("id")}};
    }
    pool["remainingCpuMs"] = balance - cost;
    pool["next"] = c.at("lane") == "short" ? "long" : "short";
    run["last"] = pool.at("revision");
    const auto deadline = std::min(run.at("deadline").get<Time>(), now + c.at("timeoutMs").get<Time>());
    job["state"] = "offered";
    job["ticket"] = ticket;
    job["attempt"] = job.at("attempt").get<int>() + 1;
    job["deadline"] = deadline;
    job["until"] = std::min(deadline, now + lease_ms);
    return Json{{"run", run.at("id")}, {"id", name}, {"job", job}, {"plan", run.at("plan")}};
}

void report(Json& run, const Json& e, Time now) {
    const auto op = label(e.at("op"));
    auto& job = run.at("jobs").at(label(e.at("id")));
    require(job.at("ticket") == e.at("ticket"));
    if (op == "stopped") {
        require(e.size() == 4 && job.at("state") == "draining");
        job["state"] = "stopped";
        if (run.at("state") != "active") return;
        if (now >= job.at("deadline").get<Time>()) return stop(run, "timeout");
    } else {
        require(run.at("state") == "active");
        if (op == "ack") {
            require(e.size() == 4 && job.at("state") == "offered");
            job["state"] = "running";
            job["until"] = std::min(job.at("deadline").get<Time>(), now + lease_ms);
            return;
        }
        require(job.at("state") == "running");
        if (op == "beat") {
            require(e.size() == 6 && number(e.at("seq"), 2147483647) > job.at("seq").get<Time>());
            hex(e.at("checkpoint"));
            job["seq"] = e.at("seq");
            job["checkpoint"] = e.at("checkpoint");
            job["until"] = std::min(job.at("deadline").get<Time>(), now + lease_ms);
            return;
        }
        // Only an already reaped attempt may report finish/transient.
        require(e.at("head") == run.at("plan").at("head") && e.at("base") == run.at("plan").at("base"));
        hex(e.at("evidence"));
        job["evidence"] = e.at("evidence");
        if (op == "finish") {
            require(e.size() == 8);
            job["exit"] = number(e.at("exit"), 255, 0);
            if (job.at("exit") != 0) {
                job["state"] = "failed";
                return stop(run, "failed");
            }
            job["state"] = "exited-zero";
            if (std::ranges::all_of(run.at("jobs"), [](const Json& j) { return j.at("state") == "exited-zero"; }))
                run["state"] = "reported";
            return;
        }
        require(op == "transient" && e.size() == 7);
        job["reason"] = "transient";
    }
    if (job.at("attempt") == 2) {
        job["state"] = "failed";
        return stop(run, "retries-exhausted");
    }
    job["state"] = "queued";
}

} // namespace

Json review_queue_event(Json& pool, const Json& event, Time now) {
    const auto op = label(event.at("op"));
    if (op == "init") {
        require(pool.is_null() && event.size() == 2);
        const auto& cap = event.at("capacity");
        require(cap.size() == 4);
        number(cap.at("slots"), 16);
        number(cap.at("cpu"), 64);
        number(cap.at("ramMiB"), 262144);
        number(cap.at("cpuMs"), 64 * 7 * day);
        pool = Json{{"schema", "review-queue/1"}, {"capacity", cap}, {"remainingCpuMs", cap.at("cpuMs")},
                    {"revision", 0}, {"clock", now}, {"next", "short"}, {"runs", Json::object()},
                    {"journal", Json::array()}};
    }
    require(pool.at("schema") == "review-queue/1" && now >= pool.at("clock").get<Time>());
    pool["clock"] = now;
    pool["revision"] = pool.at("revision").get<Time>() + 1;
    expire(pool, now);
    Json result = nullptr;
    if (op == "submit") {
        require(event.size() == 2);
        result = submit(pool, event.at("plan"), now);
    } else if (op == "claim") {
        require(event.size() == 1);
        result = claim(pool, now);
    } else if (op == "status") {
        require(event.size() == 1);
        result = pool;
    } else if (op != "init") {
        auto& run = pool.at("runs").at(label(event.at("run")));
        if (op == "cancel") {
            require(event.size() == 2 && run.at("state") == "active");
            stop(run, "cancelled");
        } else {
            report(run, event, now);
        }
        result = run.at("state");
    }
    // Keep a bounded transition trail. Status polling does not evict actual events.
    if (op != "status" && !(op == "claim" && result.is_null())) {
        Json entry{{"revision", pool.at("revision")}, {"atMs", now}, {"op", op}};
        for (auto key : {"run", "id", "seq", "checkpoint", "exit", "evidence"})
            if (event.contains(key)) entry[key] = event.at(key);
        if (op == "submit") entry["run"] = result;
        if (op == "claim" && result.contains("run")) {
            entry["run"] = result.at("run");
            entry["id"] = result.at("id");
            entry["attempt"] = result.at("job").at("attempt");
        }
        if (op == "claim" && result.contains("blocked")) entry["run"] = result.at("blocked");
        if (entry.contains("run")) entry["state"] = pool.at("runs").at(label(entry.at("run"))).at("state");
        auto& journal = pool.at("journal");
        if (journal.size() >= 64) journal.erase(journal.begin());
        journal.push_back(entry);
    }
    return Json{{"revision", pool.at("revision")}, {"atMs", now}, {"result", result}, {"formalPass", false}};
}

} // namespace revisor::worker
