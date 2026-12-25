// Domain: runtime-execution
// The execution-plan executor (worker/plan_executor.hpp, spec/feature/plan-execution.md) on real
// processes: tiny `sh` commands in a temporary Git repository. POSIX only (the commands are sh).
#include "worker/plan_executor.hpp"

#include "lapilli/crypto.hpp"
#include "lapilli/fs.hpp"
#include "lapilli/process.hpp"
#include "lapilli/test/check.hpp"

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

using namespace revisor::worker;
using lapilli::Json;
namespace stdfs = std::filesystem;

#ifndef _WIN32

namespace {

using Names = std::vector<std::string>;

void must_run(const std::vector<std::string>& argv, const stdfs::path& cwd) {
    lapilli::process::Spec spec;
    spec.argv = argv;
    spec.cwd = cwd;
    const lapilli::process::Result result = lapilli::process::run(spec);
    if (!result.ok()) throw std::runtime_error("setup command failed: " + argv[0] + " " + result.err);
}

/** A temporary directory holding a Git repository (`repo`) and an outcome directory (`out`). */
struct Fixture {
    stdfs::path root;
    stdfs::path repo;
    stdfs::path out;

    Fixture() {
        root = stdfs::temp_directory_path() / ("revisor-plan-test-" + lapilli::crypto::random_hex(8));
        repo = root / "repo";
        out = root / "out";
        stdfs::create_directories(repo / "sub");
        lapilli::fs::write_file(repo / "tracked.txt", "one\n");
        lapilli::fs::write_file(repo / "sub" / "keep.txt", "keep\n");
        must_run({"git", "init", "-q"}, repo);
        must_run({"git", "add", "-A"}, repo);
        must_run({"git", "-c", "user.name=test", "-c", "user.email=test@example.invalid", "commit", "-q", "-m", "init"}, repo);
    }
    ~Fixture() {
        std::error_code ignored;
        stdfs::remove_all(root, ignored);
    }
    Fixture(const Fixture&) = delete;
    Fixture& operator=(const Fixture&) = delete;

    PlanRunOptions options(int max_parallel = 4) const {
        PlanRunOptions options;
        options.worktree = repo;
        options.outcomes = out;
        options.generation = 3;
        options.capacity.max_parallel = max_parallel;
        return options;
    }
    Json outcome(const std::string& node_id) const {
        return lapilli::json::parse(lapilli::fs::read_file_or_throw(out / (node_id + ".json"), 1u << 20));
    }
    std::string text(const std::string& file_name) const { return lapilli::fs::read_file_or_throw(out / file_name, 1u << 20); }
};

struct NodeSpec {
    std::string id;
    long long order = 0;
    /** Run as `sh -c <script>`. */
    std::string script = "true";
    std::string role = "test";
    Names needs = {};
    std::string cleanup_of = "";
    Names resources = {};
    long long timeout_ms = 20000;
    std::string cwd = ".";
    Names env_allow = {"PATH"};
    Json stop = Json::object({{"mode", "kill-tree"}});
};

Json plan_json(const std::vector<NodeSpec>& nodes) {
    Json plan = Json::object();
    plan["schema"] = "augur.execution-plan/1";
    plan["executionPlanId"] = "xp_exec";
    plan["planDigest"] = "digest-1";
    plan["nodes"] = Json::array();
    for (const NodeSpec& spec : nodes) {
        Json node = Json::object();
        node["nodeId"] = spec.id;
        node["order"] = spec.order;
        node["role"] = spec.role;
        node["testIds"] = Json::array();
        node["requires"] = spec.needs;
        if (!spec.cleanup_of.empty()) node["cleanupOf"] = spec.cleanup_of;
        node["resources"] = Json::array();
        for (const std::string& id : spec.resources) node["resources"].push_back(Json::object({{"id", id}, {"mode", "exclusive"}, {"scope", "service"}}));
        node["isolation"] = "declared";
        node["predictability"] = "stable";
        node["environment"] = Json::object({{"profile", "sh"}});
        Json launch = Json::object();
        launch["argv"] = Json::array({"sh", "-c", spec.script});
        launch["cwd"] = spec.cwd;
        launch["envAllow"] = spec.env_allow;
        launch["timeoutMs"] = spec.timeout_ms;
        launch["stop"] = spec.stop;
        node["launch"] = launch;
        plan["nodes"].push_back(node);
    }
    return plan;
}

const Json& summary_node(const Json& summary, const std::string& node_id) {
    for (const Json& node : summary["nodes"])
        if (node["nodeId"] == node_id) return node;
    throw std::runtime_error("no summary entry for " + node_id);
}

bool overlap(const Json& left, const Json& right) {
    return left["startedAtMs"].get<long long>() < right["finishedAtMs"].get<long long>() &&
           right["startedAtMs"].get<long long>() < left["finishedAtMs"].get<long long>();
}

/** A live process that is not a zombie. */
bool alive(const std::string& pid) {
    std::ifstream stat("/proc/" + pid + "/stat");
    if (!stat) return false;
    const std::string line((std::istreambuf_iterator<char>(stat)), std::istreambuf_iterator<char>());
    const std::size_t close = line.rfind(')');
    return close != std::string::npos && close + 2 < line.size() && line[close + 2] != 'Z';
}

} // namespace

LAPILLI_TEST("independent nodes overlap in time and nodes sharing an exclusive resource do not") {
    Fixture fixture;
    const Json summary = run_execution_plan(plan_json({{.id = "free-a", .order = 0, .script = "sleep 0.4"},
                                                       {.id = "free-b", .order = 1, .script = "sleep 0.4"},
                                                       {.id = "lock-a", .order = 2, .script = "sleep 0.2", .resources = {"db"}},
                                                       {.id = "lock-b", .order = 3, .script = "sleep 0.2", .resources = {"db"}}}),
                                            fixture.options(4));
    LAPILLI_CHECK(overlap(summary_node(summary, "free-a"), summary_node(summary, "free-b")));
    LAPILLI_CHECK(!overlap(summary_node(summary, "lock-a"), summary_node(summary, "lock-b")));
    LAPILLI_CHECK(summary["peakParallel"].get<int>() >= 3);
    LAPILLI_CHECK(summary_node(summary, "lock-b")["waitedMs"].get<long long>() >= 150);
    for (const char* id : {"free-a", "free-b", "lock-a", "lock-b"}) {
        LAPILLI_CHECK_EQ(summary_node(summary, id)["termination"].get<std::string>(), std::string("exited"));
        LAPILLI_CHECK_EQ(summary_node(summary, id)["exitCode"].get<int>(), 0);
    }
    const Json timeline = summary["predictionTimeline"];
    LAPILLI_CHECK_EQ(timeline.front()["prediction"].get<std::string>(), std::string("continue"));
    LAPILLI_CHECK_EQ(timeline.back()["reason"].get<std::string>(), std::string("all_passed"));
}

LAPILLI_TEST("maxParallel 1 runs the same nodes one after another") {
    Fixture fixture;
    const Json summary = run_execution_plan(
        plan_json({{.id = "a", .order = 0, .script = "sleep 0.15"}, {.id = "b", .order = 1, .script = "sleep 0.15"}}), fixture.options(1));
    LAPILLI_CHECK(!overlap(summary_node(summary, "a"), summary_node(summary, "b")));
    LAPILLI_CHECK_EQ(summary["peakParallel"].get<int>(), 1);
    LAPILLI_CHECK(summary_node(summary, "a")["startedAtMs"].get<long long>() <= summary_node(summary, "b")["startedAtMs"].get<long long>());
}

LAPILLI_TEST("a timeout ends the whole tree, the grandchild included") {
    Fixture fixture;
    const stdfs::path pid_file = fixture.root / "grandchild.pid";
    const Json summary = run_execution_plan(
        plan_json({{.id = "slow", .order = 0, .script = "sleep 30 & echo $! > '" + pid_file.string() + "'; wait", .timeout_ms = 400}}),
        fixture.options());
    LAPILLI_CHECK_EQ(summary_node(summary, "slow")["termination"].get<std::string>(), std::string("timed_out"));
    LAPILLI_CHECK(summary["wallMs"].get<long long>() < 10000);
    std::string pid = lapilli::fs::read_file_or_throw(pid_file, 64);
    while (!pid.empty() && (pid.back() == '\n' || pid.back() == ' ')) pid.pop_back();
    LAPILLI_CHECK(!pid.empty());
    bool gone = false;
    for (int attempt = 0; attempt < 200 && !gone; attempt += 1) {
        gone = !alive(pid);
        if (!gone) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    LAPILLI_CHECK(gone);
    const Json outcome = fixture.outcome("slow");
    LAPILLI_CHECK_EQ(outcome["termination"].get<std::string>(), std::string("timed_out"));
    LAPILLI_CHECK(outcome["exitCode"].is_null());
}

LAPILLI_TEST("a cwd that leaves the worktree is refused before anything runs") {
    Fixture fixture;
    const stdfs::path marker = fixture.root / "ran.txt";
    const Json summary = run_execution_plan(plan_json({{.id = "escape", .order = 0, .script = "touch '" + marker.string() + "'", .cwd = ".."},
                                                       {.id = "inside", .order = 1, .script = "pwd", .cwd = "sub"},
                                                       {.id = "after", .order = 2, .needs = {"escape"}}}),
                                            fixture.options());
    LAPILLI_CHECK_EQ(summary_node(summary, "escape")["termination"].get<std::string>(), std::string("launch_failed"));
    LAPILLI_CHECK(!stdfs::exists(marker));
    const Json escape = fixture.outcome("escape");
    LAPILLI_CHECK(escape["exitCode"].is_null());
    LAPILLI_CHECK(!escape.contains("stdout"));
    LAPILLI_CHECK(!escape.contains("treeHashAtStart"));
    LAPILLI_CHECK_EQ(escape["startedAt"].get<std::string>(), escape["finishedAt"].get<std::string>());
    LAPILLI_CHECK_EQ(fixture.text("inside.stdout"), stdfs::canonical(fixture.repo / "sub").string() + "\n");
    LAPILLI_CHECK_EQ(fixture.outcome("after")["termination"].get<std::string>(), std::string("not_started"));
}

LAPILLI_TEST("the child sees only the allowed variables and never an AUGUR_ one") {
    Fixture fixture;
    PlanRunOptions options = fixture.options();
    EnvList environment = lapilli::process::current_environment();
    environment.emplace_back("PLAN_ALLOWED", "yes");
    environment.emplace_back("PLAN_SECRET", "no");
    environment.emplace_back("AUGUR_TOKEN", "never");
    options.environment = environment;
    run_execution_plan(plan_json({{.id = "env",
                                   .order = 0,
                                   .script = "echo \"${PLAN_ALLOWED}|${PLAN_SECRET}|${AUGUR_TOKEN}|${PLAN_ABSENT}\"",
                                   .env_allow = {"PATH", "PLAN_ALLOWED", "AUGUR_TOKEN", "PLAN_ABSENT"}}}),
                       options);
    LAPILLI_CHECK_EQ(fixture.text("env.stdout"), std::string("yes|||\n"));
}

LAPILLI_TEST("a node that changes a tracked file is seen in its tree hashes; an ignored file is not") {
    Fixture fixture;
    lapilli::fs::write_file(fixture.repo / ".gitignore", "build/\n");
    const std::string before = worktree_tree_hash(fixture.repo);
    run_execution_plan(plan_json({{.id = "quiet", .order = 0, .script = "mkdir -p build && echo x > build/out.o"},
                                  {.id = "writes", .order = 1, .script = "echo two >> tracked.txt", .needs = {"quiet"}},
                                  {.id = "drops", .order = 2, .script = "echo new > untracked.txt", .needs = {"writes"}}}),
                       fixture.options());
    const Json quiet = fixture.outcome("quiet");
    LAPILLI_CHECK_EQ(quiet["treeHashAtStart"].get<std::string>(), before);
    LAPILLI_CHECK_EQ(quiet["treeHashAtEnd"].get<std::string>(), before);
    const Json writes = fixture.outcome("writes");
    LAPILLI_CHECK_EQ(writes["treeHashAtStart"].get<std::string>(), before);
    LAPILLI_CHECK(writes["treeHashAtEnd"].get<std::string>() != before);
    const Json drops = fixture.outcome("drops");
    LAPILLI_CHECK_EQ(drops["treeHashAtStart"].get<std::string>(), writes["treeHashAtEnd"].get<std::string>());
    LAPILLI_CHECK(drops["treeHashAtEnd"].get<std::string>() != drops["treeHashAtStart"].get<std::string>());
    // The real index was not touched: nothing is staged.
    lapilli::process::Spec staged;
    staged.argv = {"git", "diff", "--cached", "--name-only"};
    staged.cwd = fixture.repo;
    LAPILLI_CHECK_EQ(lapilli::process::run(staged).out, std::string(""));
}

LAPILLI_TEST("every node gets an outcome file, the ones that never started too") {
    Fixture fixture;
    const Json summary = run_execution_plan(
        plan_json({{.id = "fails", .order = 0, .script = "echo out; echo err >&2; exit 3"},
                   {.id = "blocked", .order = 1, .needs = {"fails"}},
                   {.id = "deeper", .order = 2, .needs = {"blocked"}},
                   {.id = "passes", .order = 3, .script = "echo {nodeRunId}"}}),
        fixture.options());
    const Json fails = fixture.outcome("fails");
    LAPILLI_CHECK_EQ(fails["schema"].get<std::string>(), std::string("revisor.node-outcome/1"));
    LAPILLI_CHECK_EQ(fails["executionPlanId"].get<std::string>(), std::string("xp_exec"));
    LAPILLI_CHECK_EQ(fails["planDigest"].get<std::string>(), std::string("digest-1"));
    LAPILLI_CHECK_EQ(fails["generation"].get<int>(), 3);
    LAPILLI_CHECK_EQ(fails["termination"].get<std::string>(), std::string("exited"));
    LAPILLI_CHECK_EQ(fails["exitCode"].get<int>(), 3);
    LAPILLI_CHECK_EQ(fails["environment"]["profile"].get<std::string>(), std::string("sh"));
    LAPILLI_CHECK(!fails["environment"]["os"].get<std::string>().empty());
    LAPILLI_CHECK_EQ(fails["treeHashAtStart"].get<std::string>(), fails["treeHashAtEnd"].get<std::string>());
    for (const char* stream : {"stdout", "stderr"}) {
        const std::string bytes = fixture.text(fails[stream]["file"].get<std::string>());
        LAPILLI_CHECK_EQ(bytes, std::string(stream == std::string("stdout") ? "out\n" : "err\n"));
        LAPILLI_CHECK_EQ(fails[stream]["sha256"].get<std::string>(), lapilli::crypto::sha256_hex(bytes));
        LAPILLI_CHECK_EQ(fails[stream]["size"].get<std::size_t>(), bytes.size());
    }
    for (const char* id : {"blocked", "deeper"}) {
        const Json outcome = fixture.outcome(id);
        LAPILLI_CHECK_EQ(outcome["termination"].get<std::string>(), std::string("not_started"));
        LAPILLI_CHECK(outcome["exitCode"].is_null());
        LAPILLI_CHECK(outcome["blockedBy"] == Json::array({"fails"}));
        LAPILLI_CHECK(!outcome.contains("stdout"));
        LAPILLI_CHECK(!outcome.contains("treeHashAtStart"));
        LAPILLI_CHECK_EQ(outcome["startedAt"].get<std::string>(), outcome["finishedAt"].get<std::string>());
        LAPILLI_CHECK(!stdfs::exists(fixture.out / (std::string(id) + ".stdout")));
    }
    const Json passes = fixture.outcome("passes");
    LAPILLI_CHECK(!passes.contains("blockedBy"));
    LAPILLI_CHECK_EQ(fixture.text("passes.stdout"), passes["nodeRunId"].get<std::string>() + "\n");
    LAPILLI_CHECK_EQ(summary["predictionTimeline"].back()["prediction"].get<std::string>(), std::string("hold"));
    LAPILLI_CHECK_EQ(summary["predictionTimeline"].back()["reason"].get<std::string>(), std::string("node_failed:fails"));
}

LAPILLI_TEST("cancel stops a running node, ends the queued ones and still runs the cleanup") {
    Fixture fixture;
    const stdfs::path cleaned = fixture.root / "cleaned.txt";
    std::atomic<bool> cancel{false};
    PlanRunOptions options = fixture.options();
    options.cancel = &cancel;
    std::thread trigger([&cancel] {
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        cancel = true;
    });
    const Json summary = run_execution_plan(
        plan_json({{.id = "setup", .order = 0, .role = "setup"},
                   {.id = "long", .order = 1, .script = "sleep 30", .needs = {"setup"}},
                   {.id = "next", .order = 2, .needs = {"long"}},
                   {.id = "cleanup", .order = 3, .script = "touch '" + cleaned.string() + "'", .role = "cleanup", .cleanup_of = "setup"}}),
        options);
    trigger.join();
    LAPILLI_CHECK(summary["cancelled"].get<bool>());
    LAPILLI_CHECK(summary["wallMs"].get<long long>() < 10000);
    LAPILLI_CHECK_EQ(fixture.outcome("long")["termination"].get<std::string>(), std::string("cancelled"));
    LAPILLI_CHECK_EQ(fixture.outcome("next")["termination"].get<std::string>(), std::string("cancelled"));
    LAPILLI_CHECK_EQ(fixture.outcome("cleanup")["termination"].get<std::string>(), std::string("exited"));
    LAPILLI_CHECK(stdfs::exists(cleaned));
}

LAPILLI_TEST("a stop command ends the node; stop mode none lets it finish") {
    Fixture fixture;
    const stdfs::path flag = fixture.root / "stop.flag";
    std::atomic<bool> cancel{false};
    PlanRunOptions options = fixture.options();
    options.cancel = &cancel;
    std::thread trigger([&cancel] {
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        cancel = true;
    });
    Json stop = Json::object();
    stop["mode"] = "command";
    stop["argv"] = Json::array({"sh", "-c", "touch '" + flag.string() + "'"});
    stop["graceMs"] = 8000;
    const Json summary = run_execution_plan(
        plan_json({{.id = "polite", .order = 0, .script = "while [ ! -f '" + flag.string() + "' ]; do sleep 0.05; done; echo stopped", .stop = stop},
                   {.id = "finishes", .order = 1, .script = "sleep 0.8; echo done", .stop = Json::object({{"mode", "none"}})}}),
        options);
    trigger.join();
    LAPILLI_CHECK(summary["wallMs"].get<long long>() < 6000); // the stop command, not the grace period, ended it
    LAPILLI_CHECK_EQ(fixture.outcome("polite")["termination"].get<std::string>(), std::string("cancelled"));
    LAPILLI_CHECK_EQ(fixture.text("polite.stdout"), std::string("stopped\n"));
    LAPILLI_CHECK_EQ(fixture.outcome("finishes")["termination"].get<std::string>(), std::string("exited"));
    LAPILLI_CHECK_EQ(fixture.text("finishes.stdout"), std::string("done\n"));
}

LAPILLI_TEST("a plan the executor refuses raises the contract's code and runs nothing") {
    Fixture fixture;
    Json plan = plan_json({{.id = "../escape", .order = 0}});
    try {
        run_execution_plan(plan, fixture.options());
        LAPILLI_CHECK(false);
    } catch (const PlanError& error) {
        LAPILLI_CHECK_EQ(error.code(), std::string("plan_invalid"));
    }
    LAPILLI_CHECK(!stdfs::exists(fixture.out));
}

#else

LAPILLI_TEST("the plan executor's process cases are POSIX only") { LAPILLI_CHECK(true); }

#endif
