// Domain: runtime-execution
#include "worker/speculative_contract.hpp"

#include "cli/cloud_build.hpp"
#include "cli/cloud_build_support.hpp"
#include "cli/git.hpp"
#include "lapilli/fs.hpp"

#include <algorithm>
#include <cmath>
#include <set>

namespace revisor::worker::speculative {
namespace cb = cli::cloud_build;

void require(bool ok, const std::string& reason) {
    if (!ok) throw PlanError("speculation_refused", reason);
}

Json read(const Path& file) {
    return lapilli::json::parse(lapilli::fs::read_file_or_throw(file, 16u << 20));
}

std::string digest(const Json& object) { return cb::digest_of(object); }

void check_checkout(const Json& plan, const Path& worktree) {
    const Json& subject = plan.at("subject");
    const std::string root = lapilli::fs::to_utf8(worktree);
    const auto base = subject.at("baseSha").get<std::string>();
    const auto head = subject.at("prHeadSha").get<std::string>();
    const auto tree = subject.at("treeHash").get<std::string>();
    require(cb::is_hex(head, 40) && cb::is_hex(base, 40) && cb::is_hex(tree, 40), "invalid subject");
    require(cli::git(root, {"rev-parse", "--verify", "HEAD"}) == head &&
            cli::git(root, {"rev-parse", "--verify", base + "^{commit}"}) == base &&
            worktree_tree_hash(worktree) == tree, "checkout changed");
}

namespace {
double positive(const Json& value) {
    const auto number = value.get<double>();
    require(std::isfinite(number) && number > 0 && number <= 1e9, "invalid budget");
    return number;
}

void verify_ticket(const Json& plan, const Json& ticket, const Json& limits) {
    require(ticket.at("schema") == "revisor.plan-ticket/1" && limits.at("schema") == "revisor.plan-pool/1",
            "unsupported policy");
    Json body = plan;
    for (const auto* name : {"executionPlanId", "createdAt", "planDigest"}) body.erase(name);
    require(plan.at("planDigest") == digest(body) && cb::is_hex(plan.at("definitionDigest").get<std::string>(), 64),
            "plan changed");
    for (const auto* key : {"repository", "planDigest", "subject", "requiredTestIds"})
        require(digest(ticket.at(key)) == digest(plan.at(key)), "ticket mismatch");
    require(ticket.at("poolDigest") == digest(limits) && ticket.at("repository") == limits.at("repository"),
            "pool mismatch");
    require(cb::is_id(ticket.at("reviewId").get<std::string>(), 128) &&
            cb::is_id(ticket.at("series").get<std::string>(), 128) &&
            cb::is_hex(limits.at("environmentDigest").get<std::string>(), 64) &&
            cb::is_hex(limits.at("policyDigest").get<std::string>(), 64), "missing identity");
    require(ticket.at("generation").is_number_integer() && positive(ticket.at("generation")) >= 1 &&
            ticket.at("timeoutMs").is_number_integer() && positive(ticket.at("timeoutMs")) <= 86400000,
            "invalid generation or deadline");
    require(ticket.at("dependsOn").is_array() && ticket.at("dependsOn").size() <= 128, "bad dependencies");
    for (const auto& parent : ticket.at("dependsOn"))
        require(cb::is_hex(parent.get<std::string>(), 64), "invalid predecessor");
}

void check_node(const PlanNode& node, const Json& limits) {
    const Json& raw = node.raw;
    const auto& environment = raw.at("environment");
    // v1 describes a local invocation on the already provisioned runner. It never grants placement.
    require(environment.at("cloud") == false && raw.at("bus") == "local" &&
            raw.at("launch").at("stop").at("mode") == "kill-tree", "unsupported runner");
    const auto actual = outcome_environment(node);
    for (const auto* field : {"os", "arch", "profile"}) {
        if (environment.contains(field))
            require(environment.at(field) == limits.at(field) && environment.at(field) == actual.at(field),
                    "environment mismatch");
    }
    require(actual.at("os") == limits.at("os") && actual.at("arch") == limits.at("arch"), "wrong runner");
    require(raw.at("cost").at("cpu").is_number_integer() && raw.at("cost").at("ramMb").is_number_integer() &&
            raw.at("cost").at("gpu") == 0 && positive(raw.at("cost").at("cpu")) == node.cpu &&
            positive(raw.at("cost").at("ramMb")) == node.ram_mb, "unsupported cost");
    require(raw.at("launch").at("timeoutMs").is_number_integer() &&
            positive(raw.at("launch").at("timeoutMs")) <= 86400000, "missing execution deadline");
    require(node.id.size() == 14 && node.id.starts_with("n-") && cb::is_hex(node.id.substr(2), 12) &&
            !node.test_ids.empty(), "bad execution unit");
}
} // namespace

Json reservation(const Json& plan, const Json& ticket, const Json& limits, PlanRunOptions& options) {
    verify_ticket(plan, ticket, limits);
    const auto parsed = parse_execution_plan(plan);
    require(!parsed.nodes.empty() && parsed.nodes.size() <= 1024, "empty or oversized plan");
    std::set<std::string> seen;
    std::set<std::string> required;
    Json resources = Json::object();
    bool alone = false;
    double cpu = 0, ram = 0;
    for (const auto& node : parsed.nodes) {
        check_node(node, limits);
        for (const auto& id : node.test_ids) {
            require(!id.empty() && seen.insert(id).second && plan.at("selectedBy").at(id).is_array(),
                    "missing label or duplicate execution");
            if (node.role == "test") required.insert(id);
        }
        alone = alone || !node.isolation_declared || node.raw.at("declarationChanged") != false;
        for (const auto& resource : node.resources)
            resources[resource.id] = resources.value(resource.id, false) || resource.exclusive;
        cpu += node.cpu;
        ram += node.ram_mb;
    }
    const auto& ids = plan.at("requiredTestIds");
    require(plan.at("selectedBy").size() == seen.size() && !required.empty() && ids.is_array() && ids.size() == required.size() &&
            ids.get<std::set<std::string>>() == required, "required coverage mismatch");
    const double slots = positive(limits.at("maxParallel"));
    require(slots <= 256 && limits.at("maxParallel").is_number_integer(), "invalid concurrency");
    auto& c = options.capacity;
    c.max_parallel = alone ? 1 : std::min(static_cast<int>(slots), static_cast<int>(parsed.nodes.size()));
    c.cpu = std::min(positive(limits.at("cpu")), cpu);
    c.ram_mb = std::min(positive(limits.at("ramMb")), ram);
    for (const auto& node : parsed.nodes)
        require(node.cpu <= c.cpu && node.ram_mb <= c.ram_mb, "node exceeds runner limit");
    options.generation = ticket.at("generation").get<long long>();
    options.expected_tree = plan.at("subject").at("treeHash").get<std::string>();
    options.expected_head = plan.at("subject").at("prHeadSha").get<std::string>();
    return Json{{"exclusive", alone}, {"resources", resources}, {"maxParallel", c.max_parallel},
                {"cpu", c.cpu}, {"ramMb", c.ram_mb}};
}

Json evidence(const Json& plan, const Json& summary, const PlanRunOptions& options) {
    Json ids = Json::object();
    for (const auto& node : summary.at("nodes")) {
        const auto id = node.at("nodeId").get<std::string>();
        const auto outcome = read(options.outcomes / (id + ".json"));
        require(outcome.at("nodeId") == id && outcome.at("generation") == options.generation &&
                outcome.at("executionPlanId") == plan.at("executionPlanId") && outcome.at("planDigest") == plan.at("planDigest") &&
                outcome.at("termination") == node.at("termination") && outcome.at("exitCode") == node.at("exitCode"),
                "outcome mismatch");
        if (node.at("termination") == "exited")
            require(outcome.at("treeHashAtStart") == options.expected_tree &&
                    outcome.at("treeHashAtEnd") == options.expected_tree, "tree changed");
        ids[id] = outcome.at("nodeRunId");
    }
    return ids;
}

bool all_passed(const Json& plan, const Json& record, const Json& entry) {
    const Json& sealed = record.at("plan");
    for (const auto* key : {"executionPlanId", "planDigest", "definitionDigest", "subject", "requiredTestIds", "bundles"})
        require(digest(plan.at(key)) == digest(sealed.at(key)), "seal subject mismatch");
    require(record.at("repository") == plan.at("repository") && record.at("bus") == "execution-plan" &&
            record.at("headSha") == plan.at("subject").at("prHeadSha") &&
            sealed.at("generation") == entry.at("generation") &&
            sealed.at("executionPlanId") == entry.at("executionPlanId"), "stale seal");
    Json expected = entry.at("nodeRuns");
    for (const auto& node : record.at("nodes")) {
        const auto id = node.at("nodeId").get<std::string>();
        require(expected.at(id) == node.at("nodeRunId") && node.at("termination") == "exited", "wrong run");
        expected.erase(id);
    }
    require(expected.empty(), "missing nodes");
    Json tests = Json::object();
    for (const auto& node : plan.at("nodes"))
        for (const auto& test : node.at("testIds")) tests[test.get<std::string>()] = node.at("nodeId");
    bool success = record.at("status") == "passed";
    for (const auto& result : record.at("results")) {
        const auto id = result.at("testId").get<std::string>();
        require(tests.at(id) == result.at("nodeId"), "wrong test");
        tests.erase(id);
        if (result.at("status") != "passed") success = false;
    }
    require(tests.empty(), "incomplete seal");
    return success;
}

} // namespace revisor::worker::speculative
