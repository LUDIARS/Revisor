// Domain: review-gate
// The registered tests as units of the review's chain: how tests become bundles, and what is told while they run.
#include "worker/test_units.hpp"

#include "worker/registered_checks.hpp"
#include "worker/review_steps.hpp"

#include "lapilli/fs.hpp"
#include "lapilli/test/check.hpp"

#include <algorithm>
#include <filesystem>
#include <set>
#include <string>
#include <vector>

using namespace revisor::worker;

namespace {

std::vector<std::string> numbered(std::size_t count) {
    std::vector<std::string> names;
    for (std::size_t i = 0; i < count; ++i) names.push_back("t" + std::to_string(i + 1));
    return names;
}

/** "type step" of every event, with the result where the step ended. */
struct Told {
    std::vector<Json> events;
    CheckOptions options;

    Told() {
        options.on_unit = [this](const Json& event) { events.push_back(event); };
    }
    std::vector<std::string> lines() const {
        std::vector<std::string> out;
        for (const Json& event : events) out.push_back(event["type"].get<std::string>() + " " + event["step"].get<std::string>());
        return out;
    }
};

using Lines = std::vector<std::string>;

} // namespace

LAPILLI_TEST("a test is a unit of its own while there are few, under a key the protocol takes") {
    const auto units = bundle_units({"unit", "結合テスト", "unit", "a b", "test-2"});
    std::vector<std::string> keys;
    for (const BundleUnit& unit : units) keys.push_back(unit.key);
    LAPILLI_CHECK(keys == (std::vector<std::string>{"unit", "test-2", "test-3", "test-4", "test-5"}));
    LAPILLI_CHECK(bundle_units({}).empty());
}

LAPILLI_TEST("more tests than units share them: every test is in exactly one, in order") {
    for (const std::size_t count : {std::size_t{40}, std::size_t{41}, std::size_t{95}, std::size_t{400}}) {
        const auto units = bundle_units(numbered(count));
        LAPILLI_CHECK(units.size() == kMaxBundleUnits);
        std::size_t next = 0;
        std::set<std::string> keys;
        for (const BundleUnit& unit : units) {
            LAPILLI_CHECK(unit.first == next);
            LAPILLI_CHECK(unit.count >= count / kMaxBundleUnits && unit.count <= count / kMaxBundleUnits + 1);
            next += unit.count;
            keys.insert(unit.key);
        }
        LAPILLI_CHECK(next == count);
        LAPILLI_CHECK(keys.size() == units.size());
    }
}

LAPILLI_TEST("the setup ends with the plan, a shared unit with its last test") {
    Told told;
    TestUnits units(told.options);
    units.setup_result({{"name", "preflight"}, {"status", "passed"}});
    units.plan(numbered(41));
    units.begin(0);
    units.end(0, {{"status", "passed"}});
    units.begin(1);
    units.end(1, {{"status", "failed"}});
    units.begin(2);
    units.end(2, {{"status", "error"}, {"total", 7}, {"passed", 3}, {"failed", 4}});
    units.stop();
    LAPILLI_CHECK(told.lines() == (Lines{"begun setup", "ended setup", "begun bundle:tests-1-2", "ended bundle:tests-1-2", "begun bundle:t3",
                                         "ended bundle:t3"}));
    const Json& setup = told.events[1]["result"];
    LAPILLI_CHECK(setup["total"] == 1 && setup["passed"] == 1);
    LAPILLI_CHECK(setup["bundles"].size() == kMaxBundleUnits);
    LAPILLI_CHECK(setup["bundles"][0] == Json({{"key", "tests-1-2"}, {"count", 2}, {"names", {"t1", "t2"}}}));
    LAPILLI_CHECK(told.events[3]["result"] == Json({{"total", 2}, {"passed", 1}, {"failed", 1}, {"skipped", 0}, {"status", "failed"}}));
    LAPILLI_CHECK(told.events[5]["result"] == Json({{"total", 7}, {"passed", 3}, {"failed", 4}, {"skipped", 0}, {"status", "error"}}));
}

LAPILLI_TEST("the registered tests of a repository are told one by one, and answered as before") {
    Told told;
    told.options.worktree_path = lapilli::fs::to_utf8(std::filesystem::temp_directory_path());
#ifdef _WIN32
    const Json good = {{"command", "ver"}};
    const Json bad = {{"command", "exit"}, {"args", {"3"}}};
#else
    const Json good = {{"command", "true"}};
    const Json bad = {{"command", "false"}};
#endif
    Json first = good;
    first["name"] = "unit";
    Json second = bad;
    second["name"] = "結合テスト";
    told.options.test_cases = {first, second};
    const Json results = run_planned_tests(told.options);
    LAPILLI_CHECK(results.size() == 2);
    LAPILLI_CHECK(results[0]["status"] == "passed" && results[1]["status"] == "failed");
    LAPILLI_CHECK(told.lines() == (Lines{"begun setup", "ended setup", "begun bundle:unit", "ended bundle:unit", "begun bundle:test-2",
                                         "ended bundle:test-2"}));
}

LAPILLI_TEST("a bundle that may be repaired stays open until its last run") {
    std::vector<Json> facts;
    const StepReport::Report report = [&](const Json& record) { facts.push_back(record); };
    const Json request = {{"localPrId", "lpr_1"}, {"jobId", "job_1"}};
    const StepReport steps(report, request);
    TestSteps tests(steps);
    const auto ended = [&](const std::string& step) {
        return std::ranges::count_if(facts, [&](const Json& fact) { return fact["type"] == "ended" && fact["step"] == step; });
    };
    tests.begin(true);
    tests.unit({{"type", "begun"}, {"step", "bundle:unit"}});
    tests.unit({{"type", "ended"}, {"step", "bundle:unit"}, {"result", {{"status", "failed"}}}});
    LAPILLI_CHECK(ended("checks/tests/bundle:unit") == 0);
    tests.unit({{"type", "ended"}, {"step", "bundle:unit"}, {"result", {{"status", "passed"}}}});
    LAPILLI_CHECK(ended("checks/tests/bundle:unit") == 1);
    LAPILLI_CHECK(facts.back()["result"]["status"] == "passed");

    tests.unit({{"type", "begun"}, {"step", "bundle:e2e"}});
    tests.unit({{"type", "ended"}, {"step", "bundle:e2e"}, {"result", {{"status", "failed"}}}});
    tests.end(Json::array());
    LAPILLI_CHECK(ended("checks/tests/bundle:e2e") == 1);
    LAPILLI_CHECK(facts.back()["step"] == "checks/tests");

    tests.begin(false);
    tests.unit({{"type", "ended"}, {"step", "bundle:lint"}, {"result", {{"status", "failed"}}}});
    LAPILLI_CHECK(ended("checks/tests/bundle:lint") == 1);
}

LAPILLI_TEST("timing is absent for another head, another test or missing environment binding") {
    for (const char* problem : {"head", "name", "pool"}) {
        Told told;
        told.options.head_sha = std::string(40, 'a');
        const std::string digest(64, 'b');
        told.options.plan["testTiming"] = {
            {"prHeadSha", std::string(40, std::string(problem) == "head" ? 'c' : 'a')}, {"run", digest}, {"planDigest", digest},
            {"poolDigest", std::string(problem) == "pool" ? "" : digest},
            {"tests", Json::array({{{"name", std::string(problem) == "name" ? "other" : "unit"}, {"predictedMs", 300001}}})}};
        TestUnits units(told.options);
        units.plan({"unit"});
        units.begin(0);
        units.end(0, {{"name", "unit"}, {"status", "skipped"}, {"durationMs", 0}});
        LAPILLI_CHECK(!told.events.at(1).at("result").at("bundles").at(0).contains("timing"));
        const auto& result = told.events.at(3).at("result");
        LAPILLI_CHECK(result.at("status") == "skipped" && result.at("passed") == 0 && !result.contains("predictionErrorMs"));
    }
}
