// Domain: review-chain
// The ledger of the reviews a page follows: starting one, reading it, the server's restart.
#include "chain/review_chains.hpp"
#include "cli/file_lock.hpp"
#include "common/failure_code.hpp"
#include "common/js_date.hpp"
#include "common/js_value.hpp"

#include "lapilli/fs.hpp"
#include "lapilli/test/check.hpp"

#include <atomic>
#include <chrono>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

using namespace revisor;
using namespace std::chrono_literals;
using lapilli::Json;
namespace stdfs = std::filesystem;

namespace {

const std::string kChain = "6f1d0c1e-8c1b-4d57-9a55-0c1f5a6f0a11";
const std::string kOther = "0a3f7b52-1d0e-4c39-8a76-5b1c2d3e4f50";

struct Answer {
    int status;
    Json body;
    std::string state() const { return body.value("chainState", ""); }
    Json unit(const std::string& name) const {
        for (const Json& row : body.value("trace", Json::array()))
            if (row.value("name", "") == name) return row;
        return Json::object();
    }
    std::string code() const { return body.contains("error") ? body["error"].value("code", "") : ""; }
};

/** A state DB, a worker whose facts the test writes, and the ledger over both. */
struct Bench {
    stdfs::path directory = stdfs::temp_directory_path() / ("revisor-review-chains-test-" + cli::new_random_uuid());
    std::string path = lapilli::fs::to_utf8(directory / "revisor.db");
    std::atomic<std::int64_t> skipped_ms = 0;
    chain::ReviewJournal worker{path, {}, [this] { return now(); }};
    std::atomic<int> started = 0;
    std::atomic<bool> over = false;
    std::function<void(const std::string& job_id)> on_start = [](const std::string&) {};
    std::unique_ptr<chain::ReviewChains> chains;

    Bench() { serve(); }
    ~Bench() {
        chains.reset();
        worker.close();
        std::error_code ignored;
        stdfs::remove_all(directory, ignored);
    }
    std::int64_t now() const { return static_cast<std::int64_t>(js::now_millis()) + skipped_ms; }
    /** The server starts (again) on the same DB. */
    void serve() {
        chains.reset();
        chains = make();
    }
    /** One more server on the same DB. */
    std::unique_ptr<chain::ReviewChains> make() {
        chain::ReviewChainsOptions options;
        options.state_path = path;
        options.now = [this] { return now(); };
        options.is_over = [this](const std::string&) { return over.load(); };
        options.start_review = [this](const std::string& id, const Json&) {
            const std::string job = "job_" + std::to_string(++started);
            fact(job, {{"type", "queued"}, {"lane", "standard"}, {"ahead", 0}, {"data", {{"localPrId", id}, {"checkStatus", "queued"}}}});
            on_start(job);
            return Json{{"id", id}, {"jobId", job}};
        };
        return std::make_unique<chain::ReviewChains>(std::move(options));
    }
    void fact(const std::string& job, const Json& body) { worker.add(job, body); }
    void step(const std::string& job, const char* type, const char* name) { fact(job, {{"type", type}, {"step", name}}); }
    void pass_review(const std::string& job) {
        step(job, "ended", "queue");
        step(job, "begun", "workspace");
        step(job, "ended", "workspace");
        step(job, "begun", "checks");
        fact(job, {{"type", "verdict"}, {"checkStatus", "test_ok"}, {"reasons", 0}, {"data", {{"checkStatus", "test_ok"}}}});
        fact(job, {{"type", "closed"}});
    }

    static Answer read_answer(const portus::ChainHttpAnswer& answer) { return {answer.status, lapilli::json::parse(answer.body)}; }
    static std::string request(const std::string& chain_id, Json fields = Json::object(), int wait_ms = 50) {
        fields["ctx"] = {{"chain", chain_id}, {"call", "1"}, {"unitLimit", 256}, {"waitMs", wait_ms}};
        return lapilli::json::stringify(fields);
    }
    Answer start(const std::string& chain_id, Json fields = Json::object(), int wait_ms = 50) {
        return read_answer(chains->start("lpr_1", request(chain_id, std::move(fields), wait_ms)));
    }
    Answer read(const std::string& chain_id, int after_seq = 0) {
        return read_answer(chains->read(chain_id, "1", "afterSeq=" + std::to_string(after_seq)));
    }
    Answer read_until(const std::string& chain_id, const std::function<bool(const Answer&)>& found) {
        for (int i = 0; i < 100; ++i) {
            if (Answer answer = read(chain_id); found(answer)) return answer;
            std::this_thread::sleep_for(50ms);
        }
        return read(chain_id);
    }
};

} // namespace

LAPILLI_TEST("a review: pending at once, then what the worker writes, then the end") {
    Bench bench;
    const Answer first = bench.start(kChain);
    LAPILLI_CHECK(first.status == 200 && first.state() == "pending");
    LAPILLI_CHECK(first.unit("queue").value("status", "") == "running");
    LAPILLI_CHECK(first.body["data"].value("localPrId", "") == "lpr_1");
    bench.step("job_1", "ended", "queue");
    bench.step("job_1", "begun", "workspace");
    const Answer half = bench.read_until(kChain, [](const Answer& a) { return a.unit("workspace").value("status", "") == "running"; });
    LAPILLI_CHECK(half.unit("queue").value("status", "") == "succeeded");
    // Only what is new.
    LAPILLI_CHECK(bench.read(kChain, half.body["seq"].get<int>()).body["trace"].empty());
    bench.pass_review("job_1");
    const Answer over = bench.read_until(kChain, [](const Answer& a) { return a.state() != "pending"; });
    LAPILLI_CHECK(over.state() == "succeeded" && over.body["data"].value("checkStatus", "") == "test_ok");
}

LAPILLI_TEST("a review that ends within the wait is one answer") {
    Bench bench;
    bench.on_start = [&](const std::string& job) { bench.pass_review(job); };
    const Answer answer = bench.start(kChain, Json::object(), 5000);
    LAPILLI_CHECK(answer.state() == "succeeded");
}

LAPILLI_TEST("the same request again joins the review, another request does not") {
    Bench bench;
    std::vector<std::thread> twice;
    std::atomic<int> pending = 0;
    bench.on_start = [](const std::string&) { std::this_thread::sleep_for(100ms); };
    for (int i = 0; i < 2; ++i) twice.emplace_back([&] { pending += bench.start(kChain).state() == "pending"; });
    for (std::thread& thread : twice) thread.join();
    LAPILLI_CHECK(pending == 2 && bench.started == 1);
    const Answer changed = bench.start(kChain, {{"fastLane", true}});
    LAPILLI_CHECK(changed.status == 409 && changed.code() == "CHAIN_CONFLICT");
    LAPILLI_CHECK(bench.started == 1);
}

LAPILLI_TEST("a refusal leaves no chain") {
    Bench bench;
    std::string code = failure_code::review_in_progress;
    bench.on_start = [&](const std::string&) { throw js::ThrownError("RevisorError", "審査中", code); };
    const Answer busy = bench.start(kChain);
    LAPILLI_CHECK(busy.status == 409 && busy.code() == "REVISOR_REVIEW_IN_PROGRESS");
    code = failure_code::local_pr_not_found;
    LAPILLI_CHECK(bench.start(kChain).status == 404);
    LAPILLI_CHECK(bench.read(kChain).code() == "CHAIN_NOT_FOUND");
    const int before = bench.started;
    LAPILLI_CHECK(bench.start(kChain, {{"force", true}}).status == 403);
    LAPILLI_CHECK(bench.start(kChain, {{"fastLane", 1}}).status == 400);
    LAPILLI_CHECK(bench.start(kChain, {{"other", "x"}}).status == 400);
    LAPILLI_CHECK(bench.start("a b").status == 400);
    LAPILLI_CHECK(bench.started == before);
}

LAPILLI_TEST("the server restarts during a review: the same chain goes on") {
    Bench bench;
    (void)bench.start(kChain);
    bench.step("job_1", "ended", "queue");
    bench.step("job_1", "begun", "workspace");
    const Answer before = bench.read_until(kChain, [](const Answer& a) { return a.unit("workspace").value("status", "") == "running"; });
    bench.chains.reset();
    bench.step("job_1", "ended", "workspace"); // the worker goes on while the server is away
    bench.serve();
    const int seen = before.body["seq"].get<int>();
    const Answer later = bench.read(kChain, seen);
    LAPILLI_CHECK(later.state() == "pending" && later.body["seq"].get<int>() == seen + 1);
    LAPILLI_CHECK(later.body["trace"].size() == 1 && later.unit("workspace").value("status", "") == "succeeded");
    LAPILLI_CHECK(later.unit("workspace")["unit"] == before.unit("workspace")["unit"]);
    // The caller that lost the first answer sends it again: no second review.
    LAPILLI_CHECK(bench.start(kChain).state() == "pending" && bench.started == 1);
    bench.pass_review("job_1");
    (void)bench.read_until(kChain, [](const Answer& a) { return a.state() != "pending"; });
    const Answer over = bench.read(kChain);
    bench.serve();
    LAPILLI_CHECK(bench.read(kChain).body == over.body);
}

LAPILLI_TEST("a worker that ends without a last word") {
    Bench bench;
    (void)bench.start(kChain);
    bench.over = true;
    // The three checks come ten seconds apart; the clock is moved past them.
    const Answer answer = [&] {
        for (int i = 0; i < 40; ++i) {
            bench.skipped_ms += 10'000;
            std::this_thread::sleep_for(50ms);
            if (Answer found = bench.read(kChain); found.state() != "pending") return found;
        }
        return bench.read(kChain);
    }();
    LAPILLI_CHECK(answer.state() == "failed");
    LAPILLI_CHECK(answer.unit("queue")["error"].value("kind", "") == "interrupted");
}

LAPILLI_TEST("a chain can be read for a day after its end") {
    Bench bench;
    bench.on_start = [&](const std::string& job) { bench.pass_review(job); };
    (void)bench.start(kChain, Json::object(), 5000);
    bench.skipped_ms += 23LL * 60 * 60 * 1000;
    LAPILLI_CHECK(bench.read(kChain).state() == "succeeded");
    bench.skipped_ms += 2LL * 60 * 60 * 1000;
    bench.serve();
    LAPILLI_CHECK(bench.read(kChain).status != 200);
    LAPILLI_CHECK(bench.start(kOther, Json::object(), 5000).state() == "succeeded");
}

namespace {

/** A page's WebSocket: the messages it got. */
struct Page {
    std::mutex mutex;
    std::vector<Json> messages;
    bool ended = false;
    std::uint64_t id = 0;

    explicit Page(chain::ReviewChains& chains) {
        id = chains.connect({[this](const std::string& text) {
                                 const std::lock_guard lock(mutex);
                                 messages.push_back(lapilli::json::parse(text));
                             },
                             [this] { ended = true; }});
    }
    /** The first message `found` takes, or null after five seconds. */
    Json wait(const std::function<bool(const Json&)>& found) {
        for (int i = 0; i < 100; ++i) {
            {
                const std::lock_guard lock(mutex);
                for (const Json& message : messages)
                    if (found(message)) return message;
            }
            std::this_thread::sleep_for(50ms);
        }
        return nullptr;
    }
};

std::string chain_read(const std::string& chain_id, int request_id, int after_seq = 0) {
    return lapilli::json::stringify(
        {{"type", "chain.read"}, {"requestId", request_id}, {"chain", chain_id}, {"call", "1"}, {"afterSeq", after_seq}});
}

} // namespace

LAPILLI_TEST("a page reads a chain over its WebSocket and gets the rest pushed") {
    Bench bench;
    const Answer first = bench.start(kChain);
    Page page(*bench.chains);
    bench.chains->message(page.id, R"({"type":"something.else"})");
    bench.chains->message(page.id, chain_read(kChain, 7, first.body["seq"].get<int>()));
    const Json response = page.wait([](const Json& m) { return m.value("type", "") == "chain.response"; });
    LAPILLI_CHECK(response.value("requestId", 0) == 7 && response["envelope"]["trace"].empty());
    bench.pass_review("job_1");
    const Json last = page.wait([](const Json& m) { return m.value("type", "") == "chain.push" && m["envelope"].value("chainState", "") != "pending"; });
    LAPILLI_CHECK(last.value("requestId", 0) == 7 && last["envelope"].value("chainState", "") == "succeeded");
    // The number is free again once the chain is over.
    bench.chains->message(page.id, chain_read(kChain, 7));
    LAPILLI_CHECK(!page.ended);
}

LAPILLI_TEST("what a page may not say over its WebSocket") {
    Bench bench;
    (void)bench.start(kChain);
    Page page(*bench.chains);
    bench.chains->message(page.id, chain_read(kOther, 1));
    LAPILLI_CHECK(page.wait([](const Json& m) { return m.value("type", "") == "chain.error"; }).value("code", "") == "CHAIN_NOT_FOUND");
    bench.chains->message(page.id, R"({"type":"chain.read","requestId":2,"chain":"a b","call":"1","afterSeq":0})");
    LAPILLI_CHECK(page.wait([](const Json& m) { return m.value("requestId", 0) == 2; }).value("code", "") == "CHAIN_INVALID_ARGUMENT");
    LAPILLI_CHECK(!page.ended);
    bench.chains->message(page.id, chain_read(kChain, 3));
    bench.chains->message(page.id, chain_read(kChain, 3)); // the first still waits for pushes
    LAPILLI_CHECK(page.ended);

    Page other(*bench.chains);
    bench.chains->message(other.id, R"({"type":"chain.start","requestId":1})");
    LAPILLI_CHECK(other.ended);
    // Once it has ended, nothing it says is heard.
    bench.chains->message(other.id, chain_read(kChain, 4));
    bench.chains->disconnect(other.id);
    LAPILLI_CHECK(other.messages.empty());
}

LAPILLI_TEST("a review that nobody started here can be followed too") {
    Bench bench;
    bench.fact("job_9", {{"type", "queued"}, {"lane", "standard"}, {"ahead", 0}, {"data", {{"localPrId", "lpr_9"}, {"checkStatus", "queued"}}}});
    std::optional<std::string> found;
    for (int i = 0; i < 100 && !found; ++i) {
        std::this_thread::sleep_for(50ms);
        found = bench.chains->current("lpr_9");
    }
    LAPILLI_CHECK(found.has_value() && !bench.chains->current("lpr_1"));
    LAPILLI_CHECK(bench.read(*found).state() == "pending" && bench.read(*found).unit("queue").value("status", "") == "running");
    bench.serve(); // the same chain after a restart
    LAPILLI_CHECK(bench.chains->current("lpr_9") == found);
    bench.pass_review("job_9");
    LAPILLI_CHECK(bench.read_until(*found, [](const Answer& a) { return a.state() != "pending"; }).state() == "succeeded");
    LAPILLI_CHECK(!bench.chains->current("lpr_9"));
}

LAPILLI_TEST("a review started here has one chain, however long the start takes") {
    Bench bench;
    bench.on_start = [](const std::string&) { std::this_thread::sleep_for(500ms); }; // its first fact is already written
    (void)bench.start(kChain);
    std::this_thread::sleep_for(500ms);
    LAPILLI_CHECK(bench.chains->current("lpr_1") == kChain);
    bench.pass_review("job_1");
    (void)bench.read_until(kChain, [](const Answer& a) { return a.state() != "pending"; });
    LAPILLI_CHECK(!bench.chains->current("lpr_1"));
}

LAPILLI_TEST("a running review cannot be cancelled") {
    Bench bench;
    (void)bench.start(kChain);
    const Answer answer = Bench::read_answer(bench.chains->cancel(kChain, "1", R"({"cancelId":"c1","reason":"not-needed"})"));
    LAPILLI_CHECK(answer.status == 409 && answer.code() == "CHAIN_CANCEL_UNSUPPORTED");
}

LAPILLI_TEST("a second server on the same DB refuses the chains until the first one ends") {
    Bench bench;
    (void)bench.start(kChain);
    bench.step("job_1", "ended", "queue");
    bench.step("job_1", "begun", "workspace");
    const Answer before = bench.read_until(kChain, [](const Answer& a) { return a.unit("workspace").value("status", "") == "running"; });

    auto second = bench.make();
    const Answer again = Bench::read_answer(second->start("lpr_1", Bench::request(kChain)));
    LAPILLI_CHECK(again.status == 503 && again.code() == "CHAIN_UNAVAILABLE" && again.body["error"].value("retryable", false));
    LAPILLI_CHECK(Bench::read_answer(second->read(kChain, "1", "afterSeq=0")).status == 503);
    LAPILLI_CHECK(Bench::read_answer(second->cancel(kChain, "1", R"({"cancelId":"c1","reason":"not-needed"})")).status == 503);
    LAPILLI_CHECK(!second->current("lpr_1") && bench.started == 1);
    Page page(*second);
    second->message(page.id, chain_read(kChain, 1));
    LAPILLI_CHECK(page.wait([](const Json& m) { return m.value("type", "") == "chain.error"; }).value("code", "") == "CHAIN_UNAVAILABLE");
    LAPILLI_CHECK(bench.read(kChain).body == before.body);

    // The page that connected before gets the rest from the server that took over.
    bench.chains = std::move(second);
    const Answer after = bench.read_until(kChain, [](const Answer& a) { return a.status == 200; });
    LAPILLI_CHECK(after.body == before.body && bench.chains->current("lpr_1") == kChain);
    bench.chains->message(page.id, chain_read(kChain, 1, after.body["seq"].get<int>()));
    bench.pass_review("job_1");
    LAPILLI_CHECK(page.wait([](const Json& m) { return m.value("type", "") == "chain.push" && m["envelope"].value("chainState", "") == "succeeded"; }).is_object());
    LAPILLI_CHECK(!page.ended && bench.started == 1);
}

LAPILLI_TEST("a review that is being started when the server stops is in the ledger of the next one") {
    Bench bench;
    std::atomic<bool> begun = false;
    bench.on_start = [&](const std::string&) {
        begun = true;
        std::this_thread::sleep_for(300ms);
    };
    int status = 0;
    std::thread request([&] { status = bench.start(kChain).status; });
    while (!begun) std::this_thread::sleep_for(5ms);
    bench.chains->stop();
    request.join();
    LAPILLI_CHECK(status == 200); // its wait was over: the answer is that the review goes on
    bench.serve();
    LAPILLI_CHECK(bench.read(kChain).state() == "pending" && bench.started == 1);
}
