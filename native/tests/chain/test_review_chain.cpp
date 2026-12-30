// Domain: review-chain
// The unit tree of a review, from what the reporter and the runner write into its journal.
#include "chain/review_journal.hpp"
#include "chain/review_tree.hpp"
#include "cli/file_lock.hpp"
#include "common/js_ops.hpp"
#include "worker/local_reporter.hpp"

#include "lapilli/fs.hpp"
#include "lapilli/test/check.hpp"

#include <filesystem>
#include <iostream>
#include <map>
#include <memory>
#include <string>
#include <vector>

using namespace revisor;
using chain::ReviewFact;
using chain::ReviewJournal;
using chain::ReviewTree;
using lapilli::Json;
using portus::ChainState;
using portus::UnitStatus;
namespace stdfs = std::filesystem;

namespace {

const std::string kHead(40, 'a');

struct View {
    portus::ChainTree tree{"6f1d0c1e-8c1b-4d57-9a55-0c1f5a6f0a11", "1", "local-pr-review", {}};
    ReviewTree review;

    explicit View(const std::vector<ReviewFact>& facts) {
        for (const ReviewFact& fact : facts) review.apply(tree, fact);
    }
    /** "name:status" of every unit in the order they were added; the root without its name. */
    std::map<std::string, UnitStatus> states() const {
        std::map<std::string, UnitStatus> out;
        for (const portus::ChainUnit& row : tree.envelope().trace) out[row.name + (row.key.empty() ? "" : ":" + row.key)] = row.status;
        return out;
    }
    portus::ChainUnit unit(const std::string& name) const {
        for (const portus::ChainUnit& row : tree.envelope().trace)
            if (row.name == name) return row;
        return {};
    }
    double count(const std::string& name, const char* key) const { return unit(name).result.value_or(portus::Json()).at(key).as_number(-1); }
    std::string data(const char* key) const { return tree.envelope().data.value_or(portus::Json()).at(key).as_string(); }
};

/** One PR in memory, the reporter over it, and the journal in a state DB of its own. */
struct Bench {
    stdfs::path directory = stdfs::temp_directory_path() / ("revisor-review-chain-test-" + cli::new_random_uuid());
    std::int64_t now = 1'000'000;
    ReviewJournal journal{lapilli::fs::to_utf8(directory / "revisor.db"), {}, [this] { return now += 10; }};
    Json pull_request = {{"id", "lpr_1"}, {"number", 7}, {"status", "open"}, {"headSha", kHead}, {"baseSha", std::string(40, 'b')},
                         {"checkStatus", "queued"}, {"jobId", nullptr}};
    std::function<void()> auto_merge = [] {};
    std::unique_ptr<worker::LocalPrReporter> reporter;

    Bench() {
        worker::ReporterStore store;
        store.get_pull_request = [this](const Json&) { return pull_request; };
        store.update_pull_request = [this](const Json&, const Json& patch) { pull_request.update(patch); };
        worker::ReporterOptions options;
        options.journal = [this](const std::string& job_id, const Json& fact) { journal.add(job_id, fact); };
        options.jobs_ahead = [](const Json&) { return 2; };
        options.after_completed = [this](const Json&) { auto_merge(); };
        reporter = std::make_unique<worker::LocalPrReporter>(std::move(store), std::move(options));
    }
    ~Bench() {
        journal.close();
        std::error_code ignored;
        stdfs::remove_all(directory, ignored);
    }
    static Json job(const std::string& id, const std::string& head = kHead) {
        return {{"id", id}, {"request", {{"localPrId", "lpr_1"}, {"headSha", head}, {"reviewLane", "standard"}}}};
    }
    void step(const std::string& job_id, const char* type, const std::string& name, const Json& result = nullptr) {
        Json checkpoint = {{"localPrId", "lpr_1"}, {"jobId", job_id}, {"headSha", kHead}, {"type", type}, {"step", name}};
        if (!result.is_null()) checkpoint["result"] = result;
        reporter->review_step(checkpoint);
    }
    /** Up to the tests, which are still running. */
    void review_until_tests(const std::string& job_id) {
        reporter->queued(job(job_id));
        reporter->running(job(job_id));
        step(job_id, "ended", "workspace", {{"headSha", kHead}, {"changedFiles", 3}, {"scope", "full"}});
        step(job_id, "begun", "checks");
        step(job_id, "begun", "checks/leakage");
        step(job_id, "ended", "checks/leakage", {{"findings", 0}});
        step(job_id, "begun", "checks/analysis/head");
        step(job_id, "ended", "checks/analysis/head", {{"functions", 12}, {"violations", 0}});
        step(job_id, "ended", "checks/analysis", {{"gate", "passed"}, {"violations", 0}});
        step(job_id, "begun", "checks/tests");
    }
    View view(const std::string& job_id) { return View(journal.of_job(job_id)); }
};

} // namespace

LAPILLI_TEST("a review that passes: every stage in turn, the verdict, the auto-merge") {
    Bench bench;
    bench.reporter->queued(Bench::job("job_1"));
    LAPILLI_CHECK(bench.view("job_1").states()
                  == (std::map<std::string, UnitStatus>{{"local-pr-review", UnitStatus::running}, {"queue", UnitStatus::running},
                                                        {"workspace", UnitStatus::accepted}}));
    LAPILLI_CHECK(bench.view("job_1").count("queue", "ahead") == 2);
    LAPILLI_CHECK(bench.view("job_1").data("checkStatus") == "queued");

    bench.review_until_tests("job_1");
    View half = bench.view("job_1");
    std::cout << "fixture progress: checks/tests=" << portus::to_string(half.unit("tests").status)
              << " status=" << half.data("checkStatus") << '\n';
    LAPILLI_CHECK(half.states()["analysis"] == UnitStatus::succeeded);
    LAPILLI_CHECK(half.states()["tests"] == UnitStatus::running);
    LAPILLI_CHECK(half.states()["verdict"] == UnitStatus::accepted);
    LAPILLI_CHECK(half.count("workspace", "changedFiles") == 3);
    LAPILLI_CHECK(half.data("checkStatus") == "running");
    LAPILLI_CHECK(half.unit("tests").after == half.unit("leakage").unit);

    bench.step("job_1", "ended", "checks/tests", {{"total", 4}, {"passed", 4}, {"failed", 0}, {"skipped", 0}});
    // The registered tests again, after the reviewer: the unit is over, so nothing changes.
    bench.step("job_1", "begun", "checks/tests");
    bench.auto_merge = [&] {
        LAPILLI_CHECK(bench.view("job_1").states()["auto-merge"] == UnitStatus::running);
        LAPILLI_CHECK(bench.view("job_1").tree.state() == ChainState::pending);
        bench.pull_request["status"] = "merged";
    };
    Json done = Bench::job("job_1");
    done["result"] = {{"conclusion", "success"}, {"reviewedHeadSha", kHead}, {"reasons", Json::array()}};
    bench.reporter->completed(done);
    const View over = bench.view("job_1");
    LAPILLI_CHECK(over.tree.state() == ChainState::succeeded);
    LAPILLI_CHECK(over.data("checkStatus") == "test_ok" && over.data("headSha") == kHead && over.data("prStatus") == "merged");
    LAPILLI_CHECK(over.unit("auto-merge").result->at("merged").as_bool());
    LAPILLI_CHECK(over.unit("verdict").effect == portus::UnitEffect::committed);
}

LAPILLI_TEST("the same facts give the same tree, however they are cut up") {
    Bench bench;
    bench.review_until_tests("job_1");
    bench.reporter->failed(Bench::job("job_1"));
    const auto facts = bench.journal.of_job("job_1");
    View whole(facts);
    for (std::size_t cut = 0; cut <= facts.size(); ++cut) {
        View first(std::vector<ReviewFact>(facts.begin(), facts.begin() + static_cast<std::ptrdiff_t>(cut)));
        for (std::size_t i = cut; i < facts.size(); ++i) first.review.apply(first.tree, facts[i]);
        LAPILLI_CHECK(first.tree.envelope() == whole.tree.envelope());
    }
}

LAPILLI_TEST("a review that is sent back succeeds as a piece of work") {
    Bench bench;
    bench.review_until_tests("job_1");
    bench.auto_merge = [] {};
    Json done = Bench::job("job_1");
    done["result"] = {{"conclusion", "action_required"}, {"reasons", Json::array({"テストが失敗した"})}};
    bench.reporter->completed(done);
    View over = bench.view("job_1");
    LAPILLI_CHECK(over.tree.state() == ChainState::succeeded);
    LAPILLI_CHECK(over.data("checkStatus") == "action_required");
    LAPILLI_CHECK(over.count("verdict", "reasons") == 1);
    LAPILLI_CHECK(over.tree.envelope().data->at("reasons").items().size() == 1);
    LAPILLI_CHECK(!over.states().contains("auto-merge"));
}

LAPILLI_TEST("a review that breaks off fails in the stage it was in") {
    Bench bench;
    bench.review_until_tests("job_1");
    bench.reporter->failed(Bench::job("job_1"));
    View over = bench.view("job_1");
    LAPILLI_CHECK(over.tree.state() == ChainState::failed);
    LAPILLI_CHECK(over.unit("tests").error->kind == "test-aborted");
    LAPILLI_CHECK(over.unit("checks").error->kind == "child-failed");
    LAPILLI_CHECK(over.unit("local-pr-review").error->kind == "child-failed");
    LAPILLI_CHECK(over.states()["analysis"] == UnitStatus::succeeded);
    LAPILLI_CHECK(over.states()["verdict"] == UnitStatus::skipped);
    LAPILLI_CHECK(over.data("checkStatus") == "failed");
}

LAPILLI_TEST("the head moves during the review: superseded, never test_ok") {
    Bench bench;
    bench.review_until_tests("job_1");
    bench.pull_request["headSha"] = std::string(40, 'c');
    Json done = Bench::job("job_1");
    done["result"] = {{"conclusion", "success"}, {"reviewedHeadSha", kHead}};
    bench.reporter->completed(done);
    View over = bench.view("job_1");
    LAPILLI_CHECK(over.tree.state() == ChainState::failed);
    LAPILLI_CHECK(over.unit("local-pr-review").error->kind == "superseded");
    LAPILLI_CHECK(over.unit("verdict").error->kind == "superseded");
    LAPILLI_CHECK(over.data("headSha") == kHead);
    LAPILLI_CHECK(over.data("checkStatus") == "running");
    LAPILLI_CHECK(bench.pull_request["checkStatus"] == "running");
}

LAPILLI_TEST("a new review of the same PR ends the one before") {
    Bench bench;
    bench.review_until_tests("job_1");
    bench.reporter->queued(Bench::job("job_2"));
    LAPILLI_CHECK(bench.view("job_1").unit("local-pr-review").error->kind == "superseded");
    LAPILLI_CHECK(bench.view("job_2").tree.state() == ChainState::pending);
    // What the old worker still says changes neither.
    const auto before = bench.view("job_1").tree.envelope();
    bench.step("job_1", "ended", "checks/tests");
    LAPILLI_CHECK(bench.view("job_1").tree.envelope() == before);
    LAPILLI_CHECK(bench.view("job_2").states().size() == 3);
}

LAPILLI_TEST("the bundles of the tests are units after the setup, and forty of them fit") {
    Bench bench;
    bench.review_until_tests("job_1");
    bench.step("job_1", "begun", "checks/tests/setup");
    bench.step("job_1", "ended", "checks/tests/setup", {{"total", 1}, {"passed", 1}, {"failed", 0}, {"skipped", 0}});
    for (int i = 1; i <= 40; ++i) bench.step("job_1", "begun", "checks/tests/bundle:t" + std::to_string(i));
    bench.step("job_1", "ended", "checks/tests/bundle:t1", {{"status", "failed"}});
    View half = bench.view("job_1");
    LAPILLI_CHECK(half.states()["bundle:t1"] == UnitStatus::succeeded);
    LAPILLI_CHECK(half.states()["bundle:t40"] == UnitStatus::running);
    LAPILLI_CHECK(half.unit("bundle").after == half.unit("setup").unit);
    LAPILLI_CHECK(half.tree.unit_count() <= 55);

    // The process that runs the tests is gone.
    bench.reporter->failed(Bench::job("job_1"));
    View over = bench.view("job_1");
    LAPILLI_CHECK(over.tree.state() == ChainState::failed);
    LAPILLI_CHECK(over.states()["bundle:t1"] == UnitStatus::succeeded);
    LAPILLI_CHECK(over.states()["bundle:t40"] == UnitStatus::failed && over.states()["tests"] == UnitStatus::failed);
}

LAPILLI_TEST("a head that conflicts with its base gets its verdict without checks") {
    Bench bench;
    bench.reporter->queued(Bench::job("job_1"));
    bench.reporter->running(Bench::job("job_1"));
    bench.reporter->conflicted(Bench::job("job_1"), "base と衝突する");
    View over = bench.view("job_1");
    LAPILLI_CHECK(over.tree.state() == ChainState::succeeded);
    LAPILLI_CHECK(over.data("checkStatus") == "action_required");
    LAPILLI_CHECK(!over.states().contains("checks"));
    LAPILLI_CHECK(over.unit("verdict").after == over.unit("workspace").unit);
}

LAPILLI_TEST("a review of some stages runs them in its own order") {
    Bench bench;
    bench.reporter->queued(Bench::job("job_1"));
    bench.reporter->running(Bench::job("job_1"));
    bench.step("job_1", "ended", "workspace", {{"scope", "verification"}});
    bench.step("job_1", "begun", "checks/tests");
    bench.step("job_1", "begun", "checks/security");
    View over = bench.view("job_1");
    LAPILLI_CHECK(over.states()["tests"] == UnitStatus::running);
    LAPILLI_CHECK(over.states()["security"] == UnitStatus::running);
}

LAPILLI_TEST("a second worker that takes the job over goes on in the same tree") {
    Bench bench;
    bench.review_until_tests("job_1");
    bench.review_until_tests("job_1");
    bench.step("job_1", "ended", "checks/tests", {{"total", 1}});
    LAPILLI_CHECK(bench.view("job_1").states()["tests"] == UnitStatus::succeeded);
    LAPILLI_CHECK(bench.view("job_1").states().size() == 9);
}

LAPILLI_TEST("the journal keeps the facts of the jobs that are still talked about") {
    Bench bench;
    bench.journal.add("old", {{"type", "queued"}});
    bench.journal.add("long", {{"type", "queued"}});
    bench.now += 1000;
    const std::int64_t cut = bench.now;
    bench.journal.add("long", {{"type", "begun"}, {"step", "workspace"}});
    bench.journal.forget_quiet_since(cut);
    LAPILLI_CHECK(bench.journal.of_job("old").empty());
    LAPILLI_CHECK(bench.journal.of_job("long").size() == 2);
    const auto all = bench.journal.after(0);
    LAPILLI_CHECK(all.size() == 2 && bench.journal.after(all[0].seq).size() == 1);
}
