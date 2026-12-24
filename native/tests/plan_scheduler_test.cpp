// Domain: runtime-execution
// The execution-plan scheduler (worker/plan_scheduler.hpp, spec/feature/plan-execution.md): start
// order, capacity, leases, setup groups, isolation, dependency failures, cleanups, cancel and the
// advisory prediction. No processes: the test plays the executor.
#include "worker/plan_scheduler.hpp"

#include "lapilli/test/check.hpp"

#include <optional>
#include <string>
#include <vector>

using namespace revisor::worker;
using lapilli::Json;

namespace {

using Names = std::vector<std::string>;

struct NodeSpec {
    std::string id;
    long long order = 0;
    std::string role = "test";
    Names needs = {};
    std::string cleanup_of = "";
    /** "id:shared" / "id:exclusive". */
    Names resources = {};
    std::string isolation = "declared";
    std::string predictability = "stable";
    double cpu = 1;
    double ram_mb = 0;
};

Json node_json(const NodeSpec& spec) {
    Json node = Json::object();
    node["nodeId"] = spec.id;
    node["order"] = spec.order;
    node["role"] = spec.role;
    node["testIds"] = Json::array();
    node["requires"] = spec.needs;
    if (!spec.cleanup_of.empty()) node["cleanupOf"] = spec.cleanup_of;
    node["resources"] = Json::array();
    for (const std::string& text : spec.resources) {
        Json resource = Json::object();
        resource["id"] = text.substr(0, text.find(':'));
        resource["mode"] = text.substr(text.find(':') + 1);
        resource["scope"] = "service";
        node["resources"].push_back(resource);
    }
    node["isolation"] = spec.isolation;
    node["predictability"] = spec.predictability;
    node["cost"] = Json::object();
    node["cost"]["cpu"] = spec.cpu;
    node["cost"]["ramMb"] = spec.ram_mb;
    return node;
}

Json plan_json(const std::vector<NodeSpec>& nodes) {
    Json plan = Json::object();
    plan["schema"] = "augur.execution-plan/1";
    plan["executionPlanId"] = "xp_test";
    plan["planDigest"] = "digest";
    plan["nodes"] = Json::array();
    for (const NodeSpec& spec : nodes) plan["nodes"].push_back(node_json(spec));
    return plan;
}

struct Harness {
    InProcessLeaseTable leases;
    PlanScheduler scheduler;

    Harness(const std::vector<NodeSpec>& nodes, PlanCapacity capacity)
        : scheduler(parse_execution_plan(plan_json(nodes)), capacity, leases) {}

    Names start() {
        const Names started = scheduler.start_candidates();
        for (const std::string& id : started) scheduler.on_started(id);
        return started;
    }
    void exit(const std::string& id, int code = 0) { scheduler.on_finished(id, "exited", code); }
    std::string termination(const std::string& id) { return scheduler.node(id).termination; }
};

PlanCapacity parallel(int count) {
    PlanCapacity capacity;
    capacity.max_parallel = count;
    return capacity;
}

std::string error_code_of(const std::vector<NodeSpec>& nodes) {
    try {
        InProcessLeaseTable leases;
        PlanScheduler scheduler(parse_execution_plan(plan_json(nodes)), parallel(2), leases);
    } catch (const PlanError& error) {
        return error.code();
    }
    return "";
}

} // namespace

LAPILLI_TEST("nodes start in ascending order, whatever their place in the plan") {
    Harness run({{.id = "c", .order = 2}, {.id = "a", .order = 0}, {.id = "b", .order = 1}}, parallel(1));
    LAPILLI_CHECK(run.start() == Names{"a"});
    LAPILLI_CHECK(run.start().empty());
    run.exit("a");
    LAPILLI_CHECK(run.start() == Names{"b"});
    run.exit("b");
    LAPILLI_CHECK(run.start() == Names{"c"});
    run.exit("c");
    LAPILLI_CHECK(run.scheduler.done());
}

LAPILLI_TEST("maxParallel bounds what runs at once") {
    Harness run({{.id = "a", .order = 0}, {.id = "b", .order = 1}, {.id = "c", .order = 2}, {.id = "d", .order = 3}}, parallel(2));
    LAPILLI_CHECK(run.start() == (Names{"a", "b"}));
    LAPILLI_CHECK(run.start().empty());
    run.exit("a");
    LAPILLI_CHECK(run.start() == Names{"c"});
    LAPILLI_CHECK_EQ(run.scheduler.running_count(), 2);
}

LAPILLI_TEST("cpu and ram budgets hold, a later node that fits is backfilled, an oversized node runs alone") {
    PlanCapacity capacity = parallel(8);
    capacity.cpu = 4;
    capacity.ram_mb = 1000;
    Harness run({{.id = "heavy", .order = 0, .cpu = 3},
                 {.id = "wide", .order = 1, .cpu = 2},
                 {.id = "light", .order = 2, .cpu = 1},
                 {.id = "hungry", .order = 3, .cpu = 0, .ram_mb = 1001},
                 {.id = "giant", .order = 4, .cpu = 16}},
                capacity);
    // wide (2) does not fit beside heavy (3); light (1) does and is taken from behind it.
    LAPILLI_CHECK(run.start() == (Names{"heavy", "light"}));
    run.exit("heavy");
    LAPILLI_CHECK(run.start() == Names{"wide"});
    run.exit("light");
    LAPILLI_CHECK(run.start().empty()); // hungry and giant exceed the budget while wide runs
    run.exit("wide");
    LAPILLI_CHECK(run.start() == Names{"hungry"});
    run.exit("hungry");
    LAPILLI_CHECK(run.start() == Names{"giant"});
}

LAPILLI_TEST("shared leases coexist and an exclusive one is alone") {
    Harness run({{.id = "r1", .order = 0, .resources = {"db:shared"}},
                 {.id = "r2", .order = 1, .resources = {"db:shared"}},
                 {.id = "w", .order = 2, .resources = {"db:exclusive"}},
                 {.id = "free", .order = 3}},
                parallel(8));
    LAPILLI_CHECK(run.start() == (Names{"r1", "r2", "free"}));
    LAPILLI_CHECK(run.scheduler.node("w").state == PlanNodeState::waiting_resource);
    run.exit("r1");
    LAPILLI_CHECK(run.start().empty());
    run.exit("r2");
    LAPILLI_CHECK(run.start() == Names{"w"});
}

LAPILLI_TEST("a waiting exclusive request is not overtaken by a later shared one") {
    Harness run({{.id = "reader", .order = 0, .resources = {"db:shared"}},
                 {.id = "writer", .order = 1, .resources = {"db:exclusive"}},
                 {.id = "late-reader", .order = 2, .resources = {"db:shared"}}},
                parallel(8));
    LAPILLI_CHECK(run.start() == Names{"reader"});
    LAPILLI_CHECK(run.start().empty()); // late-reader could share with reader, but writer asked first
    run.exit("reader");
    LAPILLI_CHECK(run.start() == Names{"writer"});
    run.exit("writer");
    LAPILLI_CHECK(run.start() == Names{"late-reader"});
}

LAPILLI_TEST("leases are granted whole: a node waiting for one resource does not hold another") {
    Harness run({{.id = "a", .order = 0, .resources = {"x:exclusive"}},
                 {.id = "both", .order = 1, .resources = {"x:exclusive", "y:exclusive"}},
                 {.id = "y-only", .order = 2, .resources = {"y:exclusive"}}},
                parallel(8));
    LAPILLI_CHECK(run.start() == (Names{"a", "y-only"}));
    run.exit("y-only");
    LAPILLI_CHECK(run.start().empty());
    run.exit("a");
    LAPILLI_CHECK(run.start() == Names{"both"});
}

LAPILLI_TEST("a setup holds its resource for its group; members arbitrate inside, outsiders wait for the cleanup") {
    Harness run({{.id = "setup", .order = 0, .role = "setup", .resources = {"db:exclusive"}},
                 {.id = "one", .order = 1, .needs = {"setup"}, .resources = {"db:exclusive"}},
                 {.id = "two", .order = 2, .needs = {"setup"}, .resources = {"db:exclusive"}},
                 {.id = "reader", .order = 3, .needs = {"setup"}},
                 {.id = "outsider", .order = 4, .resources = {"db:exclusive"}},
                 {.id = "cleanup", .order = 5, .role = "cleanup", .cleanup_of = "setup", .resources = {"db:exclusive"}}},
                parallel(8));
    LAPILLI_CHECK(run.start() == Names{"setup"});
    run.exit("setup");
    // one and two both want the group's resource exclusively: one at a time. reader needs nothing.
    LAPILLI_CHECK(run.start() == (Names{"one", "reader"}));
    run.exit("one");
    LAPILLI_CHECK(run.start() == Names{"two"});
    run.exit("reader");
    LAPILLI_CHECK(run.start().empty());
    run.exit("two");
    LAPILLI_CHECK(run.start() == Names{"cleanup"}); // the outsider still waits for the group to close
    run.exit("cleanup");
    LAPILLI_CHECK(run.start() == Names{"outsider"});
}

LAPILLI_TEST("a setup without a cleanup releases when its dependents are done") {
    Harness run({{.id = "setup", .order = 0, .role = "setup", .resources = {"db:exclusive"}},
                 {.id = "body", .order = 1, .needs = {"setup"}},
                 {.id = "outsider", .order = 2, .resources = {"db:shared"}}},
                parallel(8));
    LAPILLI_CHECK(run.start() == Names{"setup"});
    run.exit("setup");
    LAPILLI_CHECK(run.start() == Names{"body"});
    run.exit("body");
    LAPILLI_CHECK(run.start() == Names{"outsider"});
}

LAPILLI_TEST("an isolation-unknown node runs alone and is not passed once it is next") {
    Harness run({{.id = "alone", .order = 0, .isolation = "unknown"},
                 {.id = "b", .order = 1},
                 {.id = "odd", .order = 2, .isolation = "something-new"}, // an unrecognized isolation is unknown too
                 {.id = "c", .order = 3},
                 {.id = "d", .order = 4}},
                parallel(2));
    LAPILLI_CHECK(run.start() == Names{"alone"}); // b does not pass the first unfinished node
    LAPILLI_CHECK(run.start().empty());           // and nothing runs beside it
    run.exit("alone");
    LAPILLI_CHECK((run.start() == Names{"b", "c"}));
    run.exit("b");
    LAPILLI_CHECK(run.start().empty()); // `odd` is next: d stays behind it while c ends
    run.exit("c");
    LAPILLI_CHECK(run.start() == Names{"odd"});
    LAPILLI_CHECK(run.start().empty());
    run.exit("odd");
    LAPILLI_CHECK(run.start() == Names{"d"});
}

LAPILLI_TEST("nodes behind an isolation-unknown node use the time it could not run in anyway") {
    Harness run({{.id = "a", .order = 0},
                 {.id = "alone", .order = 1, .isolation = "unknown"},
                 {.id = "b", .order = 2},
                 {.id = "c", .order = 3}},
                parallel(2));
    LAPILLI_CHECK((run.start() == Names{"a", "b"})); // `alone` has to wait for a, so b runs meanwhile
    run.exit("a");
    LAPILLI_CHECK(run.start().empty()); // `alone` is next now: c does not start, b is left to finish
    run.exit("b");
    LAPILLI_CHECK(run.start() == Names{"alone"});
    LAPILLI_CHECK(run.start().empty());
    run.exit("alone");
    LAPILLI_CHECK(run.start() == Names{"c"});
}

LAPILLI_TEST("an isolation-unknown node that waits for a lease lets the holders' group finish") {
    Harness run({{.id = "setup", .order = 0, .role = "setup", .resources = {"db:exclusive"}},
                 {.id = "alone", .order = 1, .resources = {"db:exclusive"}, .isolation = "unknown"},
                 {.id = "member", .order = 2, .needs = {"setup"}}},
                parallel(8));
    LAPILLI_CHECK(run.start() == Names{"setup"});
    run.exit("setup");
    LAPILLI_CHECK(run.start() == Names{"member"});
    LAPILLI_CHECK(run.scheduler.node("alone").state == PlanNodeState::waiting_resource);
    run.exit("member");
    LAPILLI_CHECK(run.start() == Names{"alone"});
}

LAPILLI_TEST("a failed prerequisite leaves every dependent not_started with the root cause") {
    Harness run({{.id = "a", .order = 0},
                 {.id = "b", .order = 1, .needs = {"a"}},
                 {.id = "c", .order = 2, .needs = {"b"}},
                 {.id = "other", .order = 3}},
                parallel(1));
    LAPILLI_CHECK(run.start() == Names{"a"});
    run.exit("a", 1);
    LAPILLI_CHECK_EQ(run.termination("b"), std::string("not_started"));
    LAPILLI_CHECK_EQ(run.termination("c"), std::string("not_started"));
    LAPILLI_CHECK(run.scheduler.node("b").blocked_by == Names{"a"});
    LAPILLI_CHECK(run.scheduler.node("c").blocked_by == Names{"a"});
    LAPILLI_CHECK(run.start() == Names{"other"});
    run.exit("other");
    LAPILLI_CHECK(run.scheduler.done());
}

LAPILLI_TEST("a timeout or an unknown termination of a prerequisite is a failure, never a success") {
    Harness run({{.id = "a", .order = 0}, {.id = "b", .order = 1, .needs = {"a"}}, {.id = "x", .order = 2}, {.id = "y", .order = 3, .needs = {"x"}}},
                parallel(2));
    LAPILLI_CHECK(run.start() == (Names{"a", "x"}));
    run.scheduler.on_finished("a", "timed_out", std::nullopt);
    run.scheduler.on_finished("x", "a-termination-from-the-future", 0);
    LAPILLI_CHECK_EQ(run.termination("b"), std::string("not_started"));
    LAPILLI_CHECK_EQ(run.termination("y"), std::string("not_started"));
    LAPILLI_CHECK(!run.scheduler.node("x").exit_code.has_value());
    LAPILLI_CHECK_EQ(run.scheduler.prediction().verdict, std::string("hold"));
}

LAPILLI_TEST("the cleanup runs after a failed body") {
    Harness run({{.id = "setup", .order = 0, .role = "setup"},
                 {.id = "body", .order = 1, .needs = {"setup"}},
                 {.id = "after", .order = 2, .needs = {"body"}},
                 {.id = "cleanup", .order = 3, .role = "cleanup", .cleanup_of = "setup"}},
                parallel(4));
    LAPILLI_CHECK(run.start() == Names{"setup"});
    run.exit("setup");
    LAPILLI_CHECK(run.start() == Names{"body"});
    run.exit("body", 2);
    LAPILLI_CHECK_EQ(run.termination("after"), std::string("not_started"));
    LAPILLI_CHECK(run.start() == Names{"cleanup"});
    run.exit("cleanup");
    LAPILLI_CHECK(run.scheduler.done());
}

LAPILLI_TEST("the cleanup runs after a failed setup that did start") {
    Harness run({{.id = "setup", .order = 0, .role = "setup"},
                 {.id = "body", .order = 1, .needs = {"setup"}},
                 {.id = "cleanup", .order = 2, .role = "cleanup", .cleanup_of = "setup"}},
                parallel(4));
    LAPILLI_CHECK(run.start() == Names{"setup"});
    run.exit("setup", 1);
    LAPILLI_CHECK_EQ(run.termination("body"), std::string("not_started"));
    LAPILLI_CHECK(run.start() == Names{"cleanup"});
}

LAPILLI_TEST("cancel ends queued nodes, names the running ones to stop and still runs the cleanup") {
    Harness run({{.id = "setup", .order = 0, .role = "setup"},
                 {.id = "body", .order = 1, .needs = {"setup"}},
                 {.id = "later", .order = 2, .needs = {"body"}},
                 {.id = "cleanup", .order = 3, .role = "cleanup", .cleanup_of = "setup"}},
                parallel(4));
    LAPILLI_CHECK(run.start() == Names{"setup"});
    run.exit("setup");
    LAPILLI_CHECK(run.start() == Names{"body"});
    run.scheduler.cancel();
    LAPILLI_CHECK(run.scheduler.nodes_to_stop() == Names{"body"});
    LAPILLI_CHECK_EQ(run.termination("later"), std::string("cancelled"));
    LAPILLI_CHECK(run.start().empty());
    run.scheduler.on_finished("body", "cancelled", std::nullopt);
    LAPILLI_CHECK(run.start() == Names{"cleanup"});
    LAPILLI_CHECK(run.scheduler.nodes_to_stop().empty()); // a cleanup is not stopped by the cancel
    run.exit("cleanup");
    LAPILLI_CHECK(run.scheduler.done());
    LAPILLI_CHECK_EQ(run.scheduler.prediction().verdict, std::string("uncertain"));
    LAPILLI_CHECK_EQ(run.scheduler.prediction().reason, std::string("cancelled"));
}

LAPILLI_TEST("the cleanup of a setup that never started is not_started") {
    Harness run({{.id = "pre", .order = 0},
                 {.id = "setup", .order = 1, .role = "setup", .needs = {"pre"}},
                 {.id = "cleanup", .order = 2, .role = "cleanup", .cleanup_of = "setup"}},
                parallel(4));
    LAPILLI_CHECK(run.start() == Names{"pre"});
    run.exit("pre", 1);
    LAPILLI_CHECK_EQ(run.termination("setup"), std::string("not_started"));
    LAPILLI_CHECK_EQ(run.termination("cleanup"), std::string("not_started"));
    LAPILLI_CHECK(run.scheduler.node("cleanup").blocked_by == Names{"setup"});
    LAPILLI_CHECK(run.scheduler.done());

    Harness cancelled({{.id = "setup", .order = 0, .role = "setup"},
                       {.id = "cleanup", .order = 1, .role = "cleanup", .cleanup_of = "setup"}},
                      parallel(4));
    cancelled.scheduler.cancel();
    LAPILLI_CHECK_EQ(cancelled.termination("setup"), std::string("cancelled"));
    LAPILLI_CHECK_EQ(cancelled.termination("cleanup"), std::string("not_started"));

    // Refused before its process ran (launch_failed without on_started): nothing to clean up.
    Harness refused({{.id = "setup", .order = 0, .role = "setup"},
                     {.id = "cleanup", .order = 1, .role = "cleanup", .cleanup_of = "setup"}},
                    parallel(4));
    LAPILLI_CHECK(refused.scheduler.start_candidates() == Names{"setup"});
    refused.scheduler.on_finished("setup", "launch_failed", std::nullopt);
    LAPILLI_CHECK_EQ(refused.termination("cleanup"), std::string("not_started"));
}

LAPILLI_TEST("the prediction goes from uncertain to continue once only stable nodes remain") {
    Harness run({{.id = "new", .order = 0, .predictability = "unknown"},
                 {.id = "flaky", .order = 1, .predictability = "volatile"},
                 {.id = "near", .order = 2, .predictability = "exposed"},
                 {.id = "odd", .order = 3, .predictability = "not-a-class"},
                 {.id = "s1", .order = 4},
                 {.id = "s2", .order = 5}},
                parallel(8));
    LAPILLI_CHECK_EQ(run.scheduler.prediction().verdict, std::string("uncertain"));
    LAPILLI_CHECK_EQ(run.scheduler.prediction().reason, std::string("remaining_uncertain:4"));
    run.start();
    run.exit("new");
    run.exit("flaky");
    run.exit("near");
    LAPILLI_CHECK_EQ(run.scheduler.prediction().reason, std::string("remaining_uncertain:1"));
    run.exit("odd");
    LAPILLI_CHECK_EQ(run.scheduler.prediction().verdict, std::string("continue"));
    LAPILLI_CHECK_EQ(run.scheduler.prediction().reason, std::string("remaining_stable:2"));
    run.exit("s1");
    run.exit("s2");
    LAPILLI_CHECK_EQ(run.scheduler.prediction().reason, std::string("all_passed"));
    LAPILLI_CHECK_EQ(prediction_reason_class("remaining_stable:2"), std::string("remaining_stable"));
}

LAPILLI_TEST("the prediction holds on a failure and while a failing node is unfinished") {
    Harness failing({{.id = "bad", .order = 0, .predictability = "failing"}, {.id = "s", .order = 1}}, parallel(1));
    LAPILLI_CHECK_EQ(failing.scheduler.prediction().verdict, std::string("hold"));
    LAPILLI_CHECK_EQ(failing.scheduler.prediction().reason, std::string("remaining_failing:bad"));
    failing.start();
    failing.exit("bad");
    LAPILLI_CHECK_EQ(failing.scheduler.prediction().verdict, std::string("continue"));

    Harness failed({{.id = "a", .order = 0}, {.id = "b", .order = 1, .needs = {"a"}}, {.id = "c", .order = 2}}, parallel(1));
    LAPILLI_CHECK_EQ(failed.scheduler.prediction().verdict, std::string("continue"));
    failed.start();
    failed.exit("a", 1);
    LAPILLI_CHECK_EQ(failed.scheduler.prediction().verdict, std::string("hold"));
    LAPILLI_CHECK_EQ(failed.scheduler.prediction().reason, std::string("node_failed:a"));
    failed.start();
    failed.exit("c");
    LAPILLI_CHECK_EQ(failed.scheduler.prediction().verdict, std::string("hold")); // a pass elsewhere does not undo it
    LAPILLI_CHECK_EQ(failed.termination("b"), std::string("not_started"));          // and the prediction changed no state
}

LAPILLI_TEST("a failed cleanup does not change the prediction") {
    Harness run({{.id = "setup", .order = 0, .role = "setup"},
                 {.id = "body", .order = 1, .needs = {"setup"}},
                 {.id = "cleanup", .order = 2, .role = "cleanup", .cleanup_of = "setup"}},
                parallel(4));
    run.start();
    run.exit("setup");
    run.start();
    run.exit("body");
    run.start();
    run.exit("cleanup", 1);
    LAPILLI_CHECK(run.scheduler.done());
    LAPILLI_CHECK_EQ(run.scheduler.prediction().reason, std::string("all_passed"));
}

LAPILLI_TEST("a lease wait that nothing running can end is broken, not waited on forever") {
    // `member` needs `outside`, which needs the resource the setup holds until `member` is done.
    Harness run({{.id = "setup", .order = 0, .role = "setup", .resources = {"db:exclusive"}},
                 {.id = "outside", .order = 1, .resources = {"db:exclusive"}},
                 {.id = "member", .order = 2, .needs = {"setup", "outside"}}},
                parallel(4));
    LAPILLI_CHECK(run.start() == Names{"setup"});
    LAPILLI_CHECK(!run.scheduler.stalled());
    run.exit("setup");
    LAPILLI_CHECK(run.start().empty());
    LAPILLI_CHECK(run.scheduler.stalled());
    run.scheduler.fail_stalled();
    LAPILLI_CHECK_EQ(run.termination("outside"), std::string("not_started"));
    LAPILLI_CHECK(run.scheduler.node("outside").blocked_by == Names{"setup"});
    LAPILLI_CHECK_EQ(run.termination("member"), std::string("not_started"));
    LAPILLI_CHECK(run.scheduler.done());
    LAPILLI_CHECK_EQ(run.scheduler.prediction().verdict, std::string("hold"));
}

LAPILLI_TEST("plans the scheduler cannot follow are refused with the contract's code") {
    LAPILLI_CHECK_EQ(error_code_of({{.id = "a", .order = 0, .needs = {"b"}}, {.id = "b", .order = 1, .needs = {"a"}}}), std::string("plan_cycle"));
    LAPILLI_CHECK_EQ(error_code_of({{.id = "a", .order = 0, .needs = {"ghost"}}}), std::string("plan_unknown_requirement"));
    LAPILLI_CHECK_EQ(error_code_of({{.id = "a", .order = 0}, {.id = "a", .order = 1}}), std::string("plan_duplicate_id"));
    LAPILLI_CHECK_EQ(error_code_of({{.id = "a", .order = 0}, {.id = "b", .order = 0}}), std::string("plan_invalid"));
    LAPILLI_CHECK_EQ(error_code_of({{.id = "a", .order = 0, .role = "benchmark"}}), std::string("plan_invalid_role"));
    LAPILLI_CHECK_EQ(error_code_of({{.id = "a", .order = 0}, {.id = "c", .order = 1, .role = "cleanup", .cleanup_of = "a"}}),
                     std::string("plan_invalid_role"));
    LAPILLI_CHECK_EQ(error_code_of({{.id = "s", .order = 0, .role = "setup"},
                                    {.id = "c", .order = 1, .role = "cleanup", .cleanup_of = "s"},
                                    {.id = "m", .order = 2, .needs = {"s", "c"}}}),
                     std::string("plan_cycle"));
    LAPILLI_CHECK_EQ(error_code_of({{.id = "s", .order = 0, .role = "setup", .resources = {"db:shared"}},
                                    {.id = "m", .order = 1, .needs = {"s"}, .resources = {"db:exclusive"}}}),
                     std::string("plan_invalid"));

    Json other = plan_json({{.id = "a", .order = 0}});
    other["schema"] = "augur.execution-plan/2";
    try {
        parse_execution_plan(other);
        LAPILLI_CHECK(false);
    } catch (const PlanError& error) {
        LAPILLI_CHECK_EQ(error.code(), std::string("schema_unsupported"));
    }
}

LAPILLI_TEST("optional fields may be absent and unknown ones are ignored") {
    Json plan = Json::object();
    plan["schema"] = "augur.execution-plan/1";
    plan["executionPlanId"] = "xp_min";
    plan["planDigest"] = "d";
    plan["somethingNew"] = 1;
    Json node = Json::object();
    node["nodeId"] = "only";
    node["order"] = 7;
    node["role"] = "test";
    node["futureField"] = Json::array();
    plan["nodes"] = Json::array({node});
    const ParsedPlan parsed = parse_execution_plan(plan);
    LAPILLI_CHECK_EQ(parsed.nodes.size(), std::size_t{1});
    LAPILLI_CHECK(!parsed.nodes[0].isolation_declared);              // absent isolation: unknown
    LAPILLI_CHECK_EQ(parsed.nodes[0].predictability, std::string("unknown"));
    LAPILLI_CHECK_EQ(parsed.nodes[0].cpu, 1.0);
}
