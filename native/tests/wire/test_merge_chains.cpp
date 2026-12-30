// Domain: service-link
// local-pr.merge over the link, with a merge the test drives step by step.
#include "common/failure_code.hpp"
#include "common/js_value.hpp"
#include "wire/link_host.hpp"

#include "fake_cernere.hpp"

#include "lapilli/fs.hpp"
#include "lapilli/test/check.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

using namespace revisor;
using merge::MergeStep;
using portus::Json;
using Record = lapilli::Json;

namespace {

constexpr auto kMerge = static_cast<std::uint16_t>(wire::OperationNumber::LocalPrMerge);
const std::string kHead(40, 'a');

int number(wire::ErrorCode value) { return static_cast<int>(value); }

struct Fixture {
    std::mutex mutex;
    Record record{{"id", "pr-1"}, {"number", 7}, {"status", "open"}, {"checkStatus", "test_ok"}, {"headSha", kHead}};
    std::atomic<int> merges{0};
    std::atomic<bool> http_merge{false};
    /** What the merge does once it has its turn. */
    std::function<void(merge::MergeProgress&)> steps = [](merge::MergeProgress&) {};
    /** Before the turn: another merge is running. */
    std::function<void()> before_turn = [] {};
    const std::filesystem::path directory = std::filesystem::temp_directory_path() / test::unique_name("revisor-merge-chains");
    const test::ThrowawayKey key;
    test::FakeCernere cernere{key.fingerprint()};
    const std::string local_name = test::unique_name("revisor");
    const std::unique_ptr<test::Caller> concordia = caller("concordia");
    std::unique_ptr<wire::LinkHost> link;

    Fixture() { std::filesystem::create_directories(directory); }
    ~Fixture() {
        link.reset();
        std::error_code ignored;
        std::filesystem::remove_all(directory, ignored);
    }

    std::unique_ptr<test::Caller> caller(const std::string& service) {
        auto out = std::make_unique<test::Caller>(service, key.fingerprint(), local_name);
        cernere.allow(service, out->key.fingerprint());
        return out;
    }
    void set(const char* name, const Record& value) {
        const std::lock_guard lock(mutex);
        record[name] = value;
    }
    void open() {
        link.reset();
        wire::LinkHostOptions options;
        options.config = {.private_key = key.pem(), .cernere_keys = {cernere.fingerprint()}, .cernere_url = "",
                          .client_id = cernere.client_id, .client_secret = cernere.client_secret};
        options.state_path = lapilli::fs::to_utf8(directory / "revisor.db");
        options.log = [](const std::string&) {};
        options.reads.pull_requests = [](const std::function<void(const Record&)>& reader) { reader(Record::array()); };
        options.reads.pull_request = options.merges.pull_request = [this](const std::string& id) -> Record {
            const std::lock_guard lock(mutex);
            return id == "pr-1" ? record : Record(nullptr);
        };
        options.reads.review_chain = [](const std::string&) { return std::nullopt; };
        options.merges.merging = [this](const std::string&) { return http_merge.load(); };
        options.merges.merge = [this](const std::string& id, const Record& merge_options, merge::MergeProgress& progress) {
            LAPILLI_CHECK(merge_options["headSha"] == kHead);
            before_turn();
            if (!progress.entered()) throw js::ThrownError("Error", "given up", failure_code::publication_busy);
            ++merges;
            steps(progress);
            set("status", "merged");
            set("mergeCommitSha", std::string(40, 'b'));
            set("publication", "published");
            const std::lock_guard lock(mutex);
            return id == "pr-1" ? record : Record(nullptr);
        };
        options.local_name = local_name;
        options.cernere_local_name = cernere.local_name;
        link = std::make_unique<wire::LinkHost>(std::move(options));
        // The register has arrived when a call is answered at all.
        (void)concordia->call_once_known({.operation = 0x0801, .contract_version = 1, .service_auth = auth(*concordia), .params = test::encoded(Json::object())});
    }
    std::string auth(const test::Caller& from) const { return cernere.token(from.service, "revisor", from.key.fingerprint()); }
    Json merge(const std::string& chain, Json params = Json::object({{"localPrId", "pr-1"}, {"headSha", kHead}})) const {
        return concordia->follow(kMerge, std::move(params), chain, [this] { return auth(*concordia); });
    }
};

void all_steps(merge::MergeProgress& progress) {
    for (const MergeStep step : {MergeStep::Prepare, MergeStep::Reland, MergeStep::Security, MergeStep::Publish, MergeStep::Settle,
                                 MergeStep::CheckoutSync, MergeStep::Announce}) {
        progress.passed(step, {{"at", static_cast<int>(step)}});
    }
}
void until_publish(merge::MergeProgress& progress) {
    for (const MergeStep step : {MergeStep::Prepare, MergeStep::Reland, MergeStep::Security}) progress.passed(step, Record::object());
}

std::string unit(const Json& outcome, const char* name) { return outcome.at("units").at(name).as_string(); }

} // namespace

LAPILLI_TEST("a merge ends with the merged record, and the same chain is not merged twice, also after a restart") {
    Fixture f;
    f.steps = all_steps;
    f.open();
    const Json outcome = f.merge("c-1");
    LAPILLI_CHECK(outcome.at("state") == Json("succeeded"));
    LAPILLI_CHECK(unit(outcome, "gate") == "succeeded none" && unit(outcome, "publish") == "succeeded committed" && unit(outcome, "announce") == "succeeded committed");
    const Json& data = outcome.at("data");
    LAPILLI_CHECK(data.at("prStatus") == Json("merged") && data.at("number") == Json(7) && data.at("publication") == Json("published"));
    LAPILLI_CHECK(data.at("mergeCommitSha") == Json(std::string(40, 'b')));
    f.open();
    LAPILLI_CHECK(f.merge("c-1") == outcome);
    LAPILLI_CHECK(f.merges == 1);
    LAPILLI_CHECK(f.merge("c-2").at("code") == Json(number(wire::ErrorCode::PrAlreadyMerged)));
}

LAPILLI_TEST("a conflict fails its step, what follows is skipped, and the caller learns the new state") {
    Fixture f;
    f.steps = [&f](merge::MergeProgress& progress) {
        progress.passed(MergeStep::Prepare, Record::object());
        f.set("checkStatus", "action_required");
        throw js::ThrownError("MergeConflictError", "conflict in /home/secret", failure_code::merge_conflict);
    };
    f.open();
    const Json outcome = f.merge("c-1");
    LAPILLI_CHECK(outcome.at("state") == Json("failed") && unit(outcome, "local-pr-merge") == "failed child-failed none");
    LAPILLI_CHECK(unit(outcome, "reland") == "failed merge-conflict none" && unit(outcome, "security") == "skipped" && unit(outcome, "announce") == "skipped");
    LAPILLI_CHECK(outcome.at("data").at("checkStatus") == Json("action_required") && outcome.at("data").at("prStatus") == Json("open"));
    LAPILLI_CHECK(outcome.dump().find("secret") == std::string::npos);
}

LAPILLI_TEST("a broken push says what it left, and a second round after a moved base goes on in the publication") {
    Fixture f;
    f.steps = [](merge::MergeProgress& progress) {
        until_publish(progress);
        progress.publish_failed(merge::PublishEffect::None);
        until_publish(progress);
        progress.publish_failed(merge::PublishEffect::Unknown);
        throw js::ThrownError("Error", "cut", failure_code::push_rejected);
    };
    f.open();
    LAPILLI_CHECK(unit(f.merge("c-1"), "publish") == "failed push-rejected unknown");
}

LAPILLI_TEST("a notice that does not arrive leaves the merge a success") {
    Fixture f;
    f.steps = [](merge::MergeProgress& progress) {
        until_publish(progress);
        progress.passed(MergeStep::Publish, {{"publication", "deferred"}});
        progress.passed(MergeStep::Settle, Record::object());
        progress.missed(MergeStep::CheckoutSync);
        progress.missed(MergeStep::Announce);
    };
    f.open();
    const Json outcome = f.merge("c-1");
    LAPILLI_CHECK(outcome.at("state") == Json("succeeded") && unit(outcome, "publish") == "succeeded none");
    LAPILLI_CHECK(unit(outcome, "checkout-sync") == "failed checkout-dirty none" && unit(outcome, "announce") == "failed notice-failed none");
}

LAPILLI_TEST("what must not be merged is refused before anything starts") {
    Fixture f;
    const auto memoria = f.caller("memoria");
    f.open();
    const auto code = [&](Json params) { return f.merge("c-" + test::unique_name("x"), std::move(params)).at("code"); };
    LAPILLI_CHECK(code(Json::object({{"localPrId", "pr-1"}, {"headSha", std::string(40, 'c')}})) == Json(number(wire::ErrorCode::StaleReview)));
    LAPILLI_CHECK(code(Json::object({{"localPrId", "none"}, {"headSha", kHead}})) == Json(number(wire::ErrorCode::LocalPrNotFound)));
    LAPILLI_CHECK(code(Json::object({{"localPrId", "pr-1"}})) == Json(number(wire::ErrorCode::InvalidArgument)));
    LAPILLI_CHECK(code(Json::object({{"localPrId", "pr-1"}, {"headSha", "HEAD"}})) == Json(number(wire::ErrorCode::InvalidArgument)));
    LAPILLI_CHECK(code(Json::object({{"localPrId", "pr-1"}, {"headSha", kHead}, {"bypassReason", "hurry"}})) == Json(number(wire::ErrorCode::Forbidden)));
    f.http_merge = true;
    LAPILLI_CHECK(code(Json::object({{"localPrId", "pr-1"}, {"headSha", kHead}})) == Json(number(wire::ErrorCode::MergeInProgress)));
    f.http_merge = false;
    const Json other = memoria->follow(kMerge, Json::object({{"localPrId", "pr-1"}, {"headSha", kHead}}), "c-1", [&] { return f.auth(*memoria); });
    LAPILLI_CHECK(other.at("code") == Json(number(wire::ErrorCode::Forbidden)));
    f.set("checkStatus", "queued");
    const Json shut = f.merge("c-9");
    LAPILLI_CHECK(unit(shut, "gate") == "failed gate-not-passed none" && unit(shut, "turn") == "skipped");
    LAPILLI_CHECK(f.merges == 0);
}

LAPILLI_TEST("a merge that ends while the server stops is read as merged after the restart") {
    Fixture f;
    std::promise<void> let_go;
    const std::shared_future<void> gate = let_go.get_future().share();
    f.steps = [gate](merge::MergeProgress& progress) {
        gate.wait();
        all_steps(progress);
    };
    f.open();
    std::future<Json> outcome = std::async(std::launch::async, [&] { return f.merge("c-1"); });
    while (f.merges == 0) std::this_thread::sleep_for(std::chrono::milliseconds(5));
    std::thread stopping([&] { f.link->stop(); });
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    let_go.set_value();
    stopping.join();
    f.open();
    const Json end = outcome.get();
    LAPILLI_CHECK(end.at("state") == Json("succeeded") && unit(end, "publish") == "succeeded committed");
    LAPILLI_CHECK(f.merges == 1);
}

LAPILLI_TEST("a merge that waits for its turn is given up when the server stops, and nothing has happened") {
    Fixture f;
    std::promise<void> let_go;
    const std::shared_future<void> gate = let_go.get_future().share();
    std::atomic<bool> waiting{false};
    f.before_turn = [&] {
        waiting = true;
        gate.wait();
    };
    f.open();
    std::future<Json> outcome = std::async(std::launch::async, [&] { return f.merge("c-1"); });
    while (!waiting) std::this_thread::sleep_for(std::chrono::milliseconds(5));
    LAPILLI_CHECK(f.merge("c-2").at("code") == Json(number(wire::ErrorCode::MergeInProgress)));
    std::thread stopping([&] { f.link->stop(); });
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    let_go.set_value();
    stopping.join();
    f.before_turn = [] {};
    f.open();
    const Json end = outcome.get();
    LAPILLI_CHECK(end.at("state") == Json("failed") && unit(end, "turn") == "failed interrupted none" && unit(end, "publish") == "skipped");
    LAPILLI_CHECK(f.merges == 0);
}
