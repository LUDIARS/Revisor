// Domain: service-link
// local-pr.submit and local-pr.review over the link. The test stands in for the service and the worker: it answers the
// submission and writes the journal of the review.
#include "chain/review_journal.hpp"
#include "common/failure_code.hpp"
#include "common/js_value.hpp"
#include "wire/link_host.hpp"

#include "fake_cernere.hpp"

#include "lapilli/fs.hpp"
#include "lapilli/test/check.hpp"

#include <atomic>
#include <chrono>
#include <filesystem>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>

using namespace revisor;
using portus::Json;
using Record = lapilli::Json;

namespace {

constexpr auto kSubmit = static_cast<std::uint16_t>(wire::OperationNumber::LocalPrSubmit);
constexpr auto kReview = static_cast<std::uint16_t>(wire::OperationNumber::LocalPrReview);
const std::string kHead(40, 'a');

Json number(wire::ErrorCode value) { return Json(static_cast<int>(value)); }

const Json kSubmission = Json::object({{"repository", "Example/Free"}, {"headRef", "feat/ready"}, {"title", "読み取りを足す"},
                                       {"body", "## 実装内容\n- 変更\n\n## 受け入れ条件\n- 動く"}, {"sessionId", "s-1"}});

struct Fixture {
    std::mutex mutex;
    Record record{{"id", "pr-1"}, {"number", 7}, {"status", "open"}, {"checkStatus", "queued"}, {"jobId", "job-1"}, {"headSha", kHead},
                  {"baseSha", std::string(40, 'b')}, {"createdAt", "2099-01-01T00:00:00.000Z"}};
    std::atomic<int> submissions{0};
    std::chrono::milliseconds submitting{0};
    std::atomic<bool> fast_lane{false};
    std::string refusal;
    const std::filesystem::path directory = std::filesystem::temp_directory_path() / test::unique_name("revisor-review-orders");
    const test::ThrowawayKey key;
    test::FakeCernere cernere{key.fingerprint()};
    const std::string local_name = test::unique_name("revisor");
    const std::unique_ptr<test::Caller> concordia = caller("concordia");
    std::unique_ptr<chain::ReviewJournal> journal;
    std::unique_ptr<wire::LinkHost> link;

    Fixture() {
        std::filesystem::create_directories(directory);
        journal = std::make_unique<chain::ReviewJournal>(path());
    }
    ~Fixture() {
        link.reset();
        journal->close();
        std::error_code ignored;
        std::filesystem::remove_all(directory, ignored);
    }
    std::string path() const { return lapilli::fs::to_utf8(directory / "revisor.db"); }
    std::unique_ptr<test::Caller> caller(const std::string& service) {
        auto out = std::make_unique<test::Caller>(service, key.fingerprint(), local_name);
        cernere.allow(service, out->key.fingerprint());
        return out;
    }
    Record set(const Record& patch) {
        const std::lock_guard lock(mutex);
        record.update(patch);
        return record;
    }
    /** One fact of the review, with the record as the chain's data. */
    void tell(Record fact, const char* job = "job-1") {
        const Record now = set(Record::object());
        fact["data"] = {{"localPrId", now["id"]}, {"number", now["number"]}, {"checkStatus", now["checkStatus"]}, {"prStatus", now["status"]}};
        journal->add(job, fact);
    }
    void open() {
        link.reset();
        wire::LinkHostOptions options;
        options.config = {.private_key = key.pem(), .cernere_keys = {cernere.fingerprint()}, .cernere_url = "",
                          .client_id = cernere.client_id, .client_secret = cernere.client_secret};
        options.state_path = path();
        options.log = [](const std::string&) {};
        options.reads.pull_requests = [](const std::function<void(const Record&)>& reader) { reader(Record::array()); };
        options.reads.review_chain = [](const std::string&) { return std::nullopt; };
        options.reads.pull_request = options.merges.pull_request = options.reviews.pull_request = [this](const std::string& id) -> Record {
            return id == "pr-1" ? set(Record::object()) : Record(nullptr);
        };
        options.merges.merging = [](const std::string&) { return false; };
        options.merges.merge = [](const std::string&, const Record&, merge::MergeProgress&) { return Record(); };
        options.reviews.fast_lane = [this] {
            if (!fast_lane) throw js::ThrownError("Error", "no lane", failure_code::fast_lane_unavailable);
        };
        options.reviews.admit = [this](const Record& submission) {
            LAPILLI_CHECK(submission["headRef"] == "feat/ready");
            if (!refusal.empty()) throw js::ThrownError("Error", "refused", refusal);
        };
        options.reviews.submit = [this](const Record& submission) {
            LAPILLI_CHECK(submission["sessionId"] == "s-1" && submission["reviewLane"] == "standard");
            ++submissions;
            std::this_thread::sleep_for(submitting);
            return set(Record::object());
        };
        options.reviews.retry = [this](const std::string& id, const Record& retry_options) {
            LAPILLI_CHECK(id == "pr-1" && retry_options["noticeSessionId"] == "s-2");
            return set({{"checkStatus", "queued"}, {"jobId", "job-2"}});
        };
        options.local_name = local_name;
        options.cernere_local_name = cernere.local_name;
        link = std::make_unique<wire::LinkHost>(std::move(options));
        // The register has arrived when a call is answered at all.
        (void)concordia->call_once_known({.operation = 0x0801, .contract_version = 1, .service_auth = auth(*concordia), .params = test::encoded(Json::object())});
    }
    std::string auth(const test::Caller& from) const { return cernere.token(from.service, "revisor", from.key.fingerprint()); }
    Json ask(std::uint16_t operation, const Json& params, const std::string& chain) const {
        return concordia->follow(operation, params, chain, [this] { return auth(*concordia); });
    }
    std::future<Json> ask_aside(std::uint16_t operation, const Json& params, const std::string& chain) const {
        return std::async(std::launch::async, [this, operation, params, chain] { return ask(operation, params, chain); });
    }
    void wait_for_submission() const {
        while (submissions == 0) std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    void start_review(const char* job = "job-1") {
        tell({{"type", "queued"}, {"lane", "standard"}, {"ahead", 0}}, job);
        set({{"checkStatus", "running"}});
        tell({{"type", "ended"}, {"step", "queue"}}, job);
        tell({{"type", "begun"}, {"step", "workspace"}}, job);
    }
    void pass(const char* job = "job-1") {
        tell({{"type", "ended"}, {"step", "workspace"}, {"result", {{"changedFiles", 3}}}}, job);
        tell({{"type", "begun"}, {"step", "checks"}}, job);
        set({{"checkStatus", "test_ok"}});
        tell({{"type", "verdict"}, {"checkStatus", "test_ok"}, {"reasons", 0}}, job);
        tell({{"type", "closed"}}, job);
    }
};

std::string unit(const Json& outcome, const char* name) { return outcome.at("units").at(name).as_string(); }
Json with(Json params, const char* name, const Json& value) {
    params.set(name, value);
    return params;
}

} // namespace

LAPILLI_TEST("a submission is followed to its verdict, and the same chain again submits nothing") {
    Fixture f;
    f.open();
    std::future<Json> running = f.ask_aside(kSubmit, kSubmission, "c-1");
    f.wait_for_submission();
    f.start_review();
    f.pass();
    const Json outcome = running.get();
    LAPILLI_CHECK(outcome.at("state") == Json("succeeded") && unit(outcome, "accept") == "succeeded committed");
    LAPILLI_CHECK(unit(outcome, "review") == "succeeded committed" && unit(outcome, "verdict") == "succeeded committed" && unit(outcome, "queue") == "succeeded none");
    LAPILLI_CHECK(outcome.at("data").at("checkStatus") == Json("test_ok") && outcome.at("data").at("number") == Json(7));
    LAPILLI_CHECK(f.ask(kSubmit, kSubmission, "c-1") == outcome);
    LAPILLI_CHECK(f.submissions == 1);
}

LAPILLI_TEST("a head that was reviewed before is answered with its verdict") {
    Fixture f;
    f.set({{"checkStatus", "test_ok"}, {"jobId", nullptr}, {"createdAt", "2026-01-01T00:00:00.000Z"}});
    f.open();
    const Json outcome = f.ask(kSubmit, kSubmission, "c-1");
    LAPILLI_CHECK(outcome.at("state") == Json("succeeded") && unit(outcome, "accept") == "succeeded none" && outcome.at("units").find("review") == nullptr);
    LAPILLI_CHECK(outcome.at("data").at("checkStatus") == Json("test_ok") && outcome.at("data").at("prStatus") == Json("open"));
}

LAPILLI_TEST("a server that starts again in the middle goes on with the same chain") {
    Fixture f;
    f.open();
    std::future<Json> running = f.ask_aside(kSubmit, kSubmission, "c-1");
    f.wait_for_submission();
    f.start_review();
    std::this_thread::sleep_for(std::chrono::milliseconds(600)); // the caller has seen the review begin
    f.open();
    LAPILLI_CHECK(running.wait_for(std::chrono::milliseconds(500)) == std::future_status::timeout);
    LAPILLI_CHECK(f.ask(kSubmit, with(kSubmission, "title", "ほかの題"), "c-1").at("code") == Json(static_cast<int>(portus::ChainError::conflict)));
    f.pass();
    const Json outcome = running.get();
    LAPILLI_CHECK(outcome.at("state") == Json("succeeded") && unit(outcome, "review") == "succeeded committed");
    LAPILLI_CHECK(outcome.at("data").at("checkStatus") == Json("test_ok"));
    LAPILLI_CHECK(f.submissions == 1);
}

LAPILLI_TEST("after a restart, reading the chain is enough to go on with it") {
    Fixture f;
    f.open();
    const Json context = Json::object({{"chain", "c-1"}, {"call", "1"}, {"unitLimit", 64}, {"waitMs", 100}});
    const celeritas::Answer asked = f.concordia->call({.operation = kSubmit, .contract_version = 1, .service_auth = f.auth(*f.concordia),
                                                       .params = test::encoded(with(kSubmission, "ctx", context))});
    LAPILLI_CHECK(asked.body.has_value() && asked.body->at("chainState") == Json("pending"));
    f.wait_for_submission();
    f.start_review();
    std::this_thread::sleep_for(std::chrono::milliseconds(600)); // the review is in the ledger
    f.open();
    const auto read = [&f](const char* chain, const test::Caller& from) {
        const Json params = Json::object({{"chain", chain}, {"call", "1"}, {"afterSeq", 0}});
        return from.call_once_known({.operation = portus::kReadChainOperation, .contract_version = portus::kChainContractVersion,
                                     .service_auth = f.auth(from), .params = test::encoded(params)});
    };
    LAPILLI_CHECK(read("c-2", *f.concordia).refused->code == static_cast<std::uint16_t>(portus::ChainError::not_found));
    const auto other = f.caller("nexus");
    LAPILLI_CHECK(read("c-1", *other).refused->code == static_cast<std::uint16_t>(portus::ChainError::not_found));
    LAPILLI_CHECK(read("c-1", *f.concordia).body->at("chainState") == Json("pending"));
    f.pass();
    std::optional<Json> state;
    for (int i = 0; i < 1000 && state != Json("succeeded"); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        state = read("c-1", *f.concordia).body->at("chainState");
    }
    LAPILLI_CHECK(state == Json("succeeded") && f.submissions == 1);
}

LAPILLI_TEST("a submission that a stopped server had not come to is made by the next one, without being asked again") {
    Fixture f;
    f.submitting = std::chrono::milliseconds(500);
    f.open();
    std::future<Json> first = f.ask_aside(kSubmit, kSubmission, "c-1");
    f.wait_for_submission();
    std::future<Json> second = f.ask_aside(kSubmit, kSubmission, "c-2");
    std::this_thread::sleep_for(std::chrono::milliseconds(200)); // it waits behind the first
    f.open();
    while (f.submissions < 2) std::this_thread::sleep_for(std::chrono::milliseconds(5));
    f.start_review();
    f.pass();
    for (std::future<Json>* running : {&first, &second}) {
        const Json outcome = running->get();
        LAPILLI_CHECK(outcome.at("state") == Json("succeeded") && unit(outcome, "accept") == "succeeded committed");
    }
    LAPILLI_CHECK(f.submissions == 2);
}

LAPILLI_TEST("another head takes the place of a submission") {
    Fixture f;
    f.open();
    std::future<Json> running = f.ask_aside(kSubmit, kSubmission, "c-1");
    f.wait_for_submission();
    f.start_review();
    f.tell({{"type", "superseded"}});
    const Json outcome = running.get();
    LAPILLI_CHECK(outcome.at("state") == Json("failed") && unit(outcome, "local-pr-submit").starts_with("failed superseded"));
    LAPILLI_CHECK(unit(outcome, "review").starts_with("failed superseded"));
}

LAPILLI_TEST("another review of a pull request is a chain of its own") {
    Fixture f;
    f.set({{"checkStatus", "action_required"}, {"jobId", nullptr}});
    f.open();
    const Json params = Json::object({{"localPrId", "pr-1"}, {"sessionId", "s-2"}});
    LAPILLI_CHECK(f.ask(kReview, with(params, "fastLane", true), "c-0").at("code") == number(wire::ErrorCode::FastLaneUnavailable));
    LAPILLI_CHECK(f.ask(kReview, with(params, "force", true), "c-0").at("code") == number(wire::ErrorCode::Forbidden));
    LAPILLI_CHECK(f.ask(kReview, with(params, "localPrId", "none"), "c-0").at("code") == number(wire::ErrorCode::LocalPrNotFound));
    f.start_review("job-2");
    f.set({{"checkStatus", "action_required"}});
    std::future<Json> running = f.ask_aside(kReview, params, "c-1");
    while (f.set(Record::object())["jobId"].is_null()) std::this_thread::sleep_for(std::chrono::milliseconds(5));
    LAPILLI_CHECK(f.ask(kReview, params, "c-2").at("code") == number(wire::ErrorCode::ReviewInProgress));
    f.pass("job-2");
    const Json outcome = running.get();
    LAPILLI_CHECK(outcome.at("state") == Json("succeeded") && unit(outcome, "verdict") == "succeeded committed");
}

LAPILLI_TEST("what cannot be submitted is refused, or fails its acceptance") {
    Fixture f;
    const auto memoria = f.caller("memoria");
    f.open();
    LAPILLI_CHECK(f.ask(kSubmit, with(kSubmission, "title", "no Japanese"), "c-0").at("code") == number(wire::ErrorCode::InvalidArgument));
    LAPILLI_CHECK(f.ask(kSubmit, with(kSubmission, "extra", 1), "c-0").at("code") == number(wire::ErrorCode::InvalidArgument));
    f.refusal = failure_code::repository_not_found;
    LAPILLI_CHECK(f.ask(kSubmit, kSubmission, "c-0").at("code") == number(wire::ErrorCode::RepositoryNotFound));
    f.refusal = failure_code::base_mismatch;
    LAPILLI_CHECK(f.ask(kSubmit, kSubmission, "c-0").at("code") == number(wire::ErrorCode::BaseMismatch));
    f.refusal.clear();
    LAPILLI_CHECK(memoria->follow(kSubmit, kSubmission, "c-0", [&] { return f.auth(*memoria); }).at("code") == number(wire::ErrorCode::Forbidden));
    LAPILLI_CHECK(f.submissions == 0);
}
