// Domain: service-link
// What the link serves beside the merges and the reviews: the reads that may take seconds, and the writes that answer once.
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
#include <latch>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

using namespace revisor;
using portus::Json;
using Record = lapilli::Json;
using wire::ErrorCode;
using wire::OperationNumber;

namespace {

const std::string kHead(40, 'a');

Json number(ErrorCode value) { return static_cast<int>(value); }

struct Fixture {
    std::mutex mutex;
    std::string logged;
    Record record{{"id", "pr-1"}, {"number", 7}, {"status", "open"}, {"checkStatus", "queued"}, {"headSha", kHead}};
    std::atomic<int> writes{0};
    wire::QuerySources queries;
    wire::WriteSources writers;
    const std::filesystem::path directory = std::filesystem::temp_directory_path() / test::unique_name("revisor-link-host");
    const test::ThrowawayKey key;
    test::FakeCernere cernere{key.fingerprint()};
    const std::string local_name = test::unique_name("revisor");
    const std::unique_ptr<test::Caller> concordia = caller("concordia");
    const std::unique_ptr<test::Caller> augur = caller("augur");
    std::unique_ptr<wire::LinkHost> link;

    Fixture() {
        std::filesystem::create_directories(directory);
        queries.repository = [](const std::string& id) -> Record {
            return id == "r-1" ? Record{{"id", id}, {"repository", "Example/Free"}} : Record(nullptr);
        };
        writers.record_verification = [this](const std::string&, const Record& verification) {
            const std::lock_guard lock(mutex);
            record["externalVerification"] = verification;
            record["externalVerification"]["recordedAt"] = "2026-12-26T00:00:0" + std::to_string(++writes) + ".000Z";
            record["decision"] = {{"externalVerification", {{"current", true}}}};
            return record;
        };
    }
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
    std::string log() {
        const std::lock_guard lock(mutex);
        return logged;
    }
    void open() {
        wire::LinkHostOptions options;
        options.config = {.private_key = key.pem(), .cernere_keys = {cernere.fingerprint()}, .cernere_url = "",
                          .client_id = cernere.client_id, .client_secret = cernere.client_secret};
        options.state_path = lapilli::fs::to_utf8(directory / "revisor.db");
        options.log = [this](const std::string& line) {
            const std::lock_guard lock(mutex);
            logged += line + "\n";
        };
        options.reads.pull_requests = [this](const std::function<void(const Record&)>& reader) {
            const std::lock_guard lock(mutex);
            reader(Record::array({record}));
        };
        options.reads.pull_request = [this](const std::string& id) -> Record {
            const std::lock_guard lock(mutex);
            return id == "pr-1" ? record : Record(nullptr);
        };
        options.reads.review_chain = [](const std::string&) { return std::nullopt; };
        options.queries = queries;
        options.writes = writers;
        options.local_name = local_name;
        options.cernere_local_name = cernere.local_name;
        link = std::make_unique<wire::LinkHost>(std::move(options));
        // The register has arrived when a call is answered at all.
        (void)concordia->call_once_known(request(*concordia, OperationNumber::LocalPrList, Json::object()));
    }
    std::string auth(const test::Caller& from) const { return cernere.token(from.service, "revisor", from.key.fingerprint()); }
    celeritas::Outgoing request(const test::Caller& from, OperationNumber operation, const Json& params) const {
        return {.operation = static_cast<std::uint16_t>(operation), .contract_version = 1, .service_auth = auth(from), .params = test::encoded(params)};
    }
    /** The body, or the number of the refusal. */
    Json call(const test::Caller& from, OperationNumber operation, const Json& params) const {
        const celeritas::Answer answer = from.call_once_known(request(from, operation, params));
        if (answer.refused) return static_cast<int>(answer.refused->code);
        return answer.body.value_or(answer.reason);
    }
    Json follow(OperationNumber operation, Json params, const std::string& chain) const {
        return concordia->follow(static_cast<std::uint16_t>(operation), std::move(params), chain, [this] { return auth(*concordia); });
    }
};

Record version_of(const std::string& service, bool reachable) {
    return {{"service", service}, {"cwd", "/home/secret"}, {"port", 1234}, {"version", "1.2.0"}, {"running", {{"reachable", reachable}, {"version", nullptr}}}};
}
Json context(const char* chain) { return Json::object({{"chain", chain}, {"call", "1"}, {"unitLimit", 256}, {"waitMs", 50}}); }
Json changes(const char* repository) { return Json::object({{"repositoryId", repository}, {"from", "v1"}}); }

Json verification(const std::string& head) {
    return Json::object({{"number", 7}, {"source", "augur"}, {"headSha", head}, {"runId", "run-1"}, {"decision", "accept"}, {"by", "tester"},
                         {"at", "2026-12-26T00:00:00.000Z"},
                         {"summary", Json::object({{"total", 1}, {"passed", 1}, {"failed", 0}, {"skipped", 0}, {"error", 0}})},
                         {"bundle", Json::object({{"kind", "tests"}, {"testIds", Json::array({"t-1"})}})}, {"reportUrl", nullptr}, {"note", nullptr}});
}

} // namespace

LAPILLI_TEST("the versions of several services are read side by side, and one that is away or unknown fails alone") {
    Fixture f;
    std::latch together(3); // hangs when they are read one after the other
    f.queries.versions = [&together](const std::string& service) -> Record {
        together.arrive_and_wait();
        Record services = Record::array();
        if (service != "none") services.push_back(version_of(service, service == "up"));
        return {{"requested", service}, {"found", service != "none"}, {"services", services}};
    };
    f.open();
    const Json outcome = f.follow(OperationNumber::ServiceVersionRead, Json::object({{"services", Json::array({"up", "away", "none", "up"})}}), "c-1");
    LAPILLI_CHECK(outcome.at("state") == Json("succeeded"));
    LAPILLI_CHECK(outcome.at("data") == Json::object({{"failed", 2}, {"services", 3}}));
    const Json& up = outcome.at("results").at("up").at("services").items().at(0);
    LAPILLI_CHECK(up.at("version") == Json("1.2.0") && up.at("port") == Json(1234) && up.find("cwd") == nullptr);
    LAPILLI_CHECK(outcome.at("results").at("away").at("services").items().size() == 1);
    LAPILLI_CHECK(outcome.at("results").at("none").at("services").items().empty());
}

LAPILLI_TEST("the versions need names, and what cannot be read fails that one with its text in the log alone") {
    Fixture f;
    f.queries.versions = [](const std::string&) -> Record { throw std::runtime_error("cannot open /home/secret"); };
    f.open();
    for (const Json& services : {Json::array(), Json::array({""}), Json::array({"a,b"}), Json(portus::Json::Array(33, Json("x"))), Json("a")}) {
        LAPILLI_CHECK(f.follow(OperationNumber::ServiceVersionRead, Json::object({{"services", services}}), test::unique_name("c")).at("code") == number(ErrorCode::InvalidArgument));
    }
    const Json broken = f.follow(OperationNumber::ServiceVersionRead, Json::object({{"services", Json::array({"a"})}}), "c-1");
    LAPILLI_CHECK(broken.at("units").at("service") == Json("failed interrupted none") && broken.at("state") == Json("succeeded"));
    LAPILLI_CHECK(broken.dump().find("secret") == std::string::npos && f.log().find("/home/secret") != std::string::npos);
}

LAPILLI_TEST("the changes of a repository come as one answer, cut to what fits") {
    Fixture f;
    f.queries.changes = [](const Record&, const std::optional<std::string>& from, const std::optional<std::string>& to) -> Record {
        LAPILLI_CHECK(from == "v1" && !to);
        Record commits = Record::array();
        for (int i = 0; i < 1200; ++i) commits.push_back({{"sha", kHead}, {"subject", "s"}});
        std::string markdown;
        for (int i = 0; i < 9000; ++i) markdown += "- a line\n";
        return {{"from", *from}, {"to", kHead}, {"commits", commits}, {"pullRequests", Record::array({{{"number", 7}, {"title", "t"}}})},
                {"markdown", markdown}, {"notice", "n"}};
    };
    f.open();
    const Json outcome = f.follow(OperationNumber::RepositoryChangesRead, changes("r-1"), "c-1");
    const Json& data = outcome.at("data");
    LAPILLI_CHECK(outcome.at("state") == Json("succeeded") && data.at("notice") == Json("n") && data.at("truncated") == Json(true));
    LAPILLI_CHECK(data.at("commits").items().size() == 1000 && data.at("pullRequests").items().at(0).at("number") == Json(7));
    LAPILLI_CHECK(data.at("markdown").as_string().ends_with("- a line") && data.at("markdown").as_string().size() < 49'152);
}

LAPILLI_TEST("a version that is not there differs from a repository that cannot be read") {
    Fixture f;
    f.queries.changes = [](const Record&, const std::optional<std::string>&, const std::optional<std::string>& to) -> Record {
        throw js::ThrownError("Error", "git log failed: /home/secret", to ? failure_code::revision_not_found : "");
    };
    f.open();
    const auto root = [&](Json params) { return f.follow(OperationNumber::RepositoryChangesRead, std::move(params), test::unique_name("c")); };
    LAPILLI_CHECK(root(changes("r-1")).at("units").at("repository-changes-read") == Json("failed git-unavailable none"));
    LAPILLI_CHECK(root(Json::object({{"repositoryId", "r-1"}, {"to", "v9"}})).at("units").at("repository-changes-read") == Json("failed revision-not-found none"));
    LAPILLI_CHECK(root(changes("r-2")).at("code") == number(ErrorCode::RepositoryNotFound));
    LAPILLI_CHECK(root(Json::object({{"repositoryId", "r-1"}, {"to", "-v1"}})).at("code") == number(ErrorCode::InvalidArgument));
}

LAPILLI_TEST("a fifth read of changes is told to come back, and the same chain again is not a new one") {
    Fixture f;
    std::promise<void> go;
    std::latch running(4);
    f.queries.changes = [&, gate = go.get_future().share()](const Record&, const auto&, const auto&) -> Record {
        running.count_down();
        gate.wait();
        return {{"from", nullptr}, {"to", kHead}, {"commits", Record::array()}, {"pullRequests", Record::array()}, {"markdown", ""}, {"notice", ""}};
    };
    f.open();
    std::vector<std::future<Json>> four;
    for (int i = 0; i < 4; ++i) {
        four.push_back(std::async(std::launch::async, [&f, i] { return f.follow(OperationNumber::RepositoryChangesRead, changes("r-1"), "c-" + std::to_string(i)); }));
    }
    running.wait();
    const Json params = Json::object({{"repositoryId", "r-1"}, {"from", "v1"}, {"ctx", context("c-5")}});
    const celeritas::Answer fifth = f.concordia->call(f.request(*f.concordia, OperationNumber::RepositoryChangesRead, params));
    LAPILLI_CHECK(fifth.refused && fifth.refused->code == static_cast<std::uint16_t>(portus::ChainError::busy) && fifth.refused->retryable);
    go.set_value();
    for (std::future<Json>& one : four) LAPILLI_CHECK(one.get().at("state") == Json("succeeded"));
}

LAPILLI_TEST("a queued pull request moves to the fast lane, and what forbids it has its number") {
    Fixture f;
    std::string code;
    f.writers.promote = [&code](const std::string& id, const std::optional<std::string>& session) -> Record {
        LAPILLI_CHECK(id == "pr-1" && session == "s-1");
        if (!code.empty()) throw js::ThrownError("Error", "no", code);
        return {{"reviewLane", "fast"}};
    };
    f.open();
    const Json params = Json::object({{"localPrId", "pr-1"}, {"sessionId", "s-1"}});
    LAPILLI_CHECK(f.call(*f.concordia, OperationNumber::LocalPrPromote, params) == Json::object({{"reviewLane", "fast"}}));
    for (const auto& [failure, expected] : {std::pair{failure_code::not_queued, ErrorCode::NotQueued}, {failure_code::forbidden, ErrorCode::Forbidden},
                                            {failure_code::fast_lane_unavailable, ErrorCode::FastLaneUnavailable}, {"REVISOR_OTHER", ErrorCode::Internal}}) {
        code = failure;
        LAPILLI_CHECK(f.call(*f.concordia, OperationNumber::LocalPrPromote, params) == number(expected));
    }
    LAPILLI_CHECK(f.call(*f.augur, OperationNumber::LocalPrPromote, params) == number(ErrorCode::Forbidden));
}

LAPILLI_TEST("closes that wait for a merge hold up nothing else") {
    Fixture f;
    std::promise<void> go;
    f.writers.close = [gate = go.get_future().share()](const std::string&, const std::string& reason) -> Record {
        LAPILLI_CHECK(reason == "not needed");
        gate.wait();
        return {{"status", "closed"}};
    };
    f.open();
    const Json params = Json::object({{"localPrId", "pr-1"}, {"reason", "not needed"}});
    LAPILLI_CHECK(f.call(*f.concordia, OperationNumber::LocalPrClose, Json::object({{"localPrId", "pr-1"}})) == number(ErrorCode::InvalidArgument));
    std::vector<std::future<Json>> closes;
    for (int i = 0; i < 6; ++i) closes.push_back(std::async(std::launch::async, [&] { return f.call(*f.concordia, OperationNumber::LocalPrClose, params); }));
    const auto asked = std::chrono::steady_clock::now();
    LAPILLI_CHECK(f.call(*f.concordia, OperationNumber::LocalPrRead, Json::object({{"localPrId", "pr-1"}})).at("number") == Json(7));
    LAPILLI_CHECK(std::chrono::steady_clock::now() - asked < std::chrono::seconds(5));
    go.set_value();
    for (std::future<Json>& close : closes) LAPILLI_CHECK(close.get() == Json::object({{"prStatus", "closed"}}));
}

LAPILLI_TEST("a verification is recorded for the head it names, and the same run once") {
    Fixture f;
    f.open();
    const auto record = [&](const Json& params) { return f.call(*f.augur, OperationNumber::LocalPrVerificationRecord, params); };
    const Json first = record(verification(kHead));
    LAPILLI_CHECK(first == Json::object({{"current", true}, {"recordedAt", "2026-12-26T00:00:01.000Z"}}));
    LAPILLI_CHECK(record(verification(kHead)) == first && f.writes == 1);
    LAPILLI_CHECK(record(verification(std::string(40, 'b'))) == number(ErrorCode::StaleReview));
    Json incomplete = verification(kHead);
    incomplete.set("decision", "reject");
    LAPILLI_CHECK(record(incomplete) == number(ErrorCode::InvalidArgument));
    LAPILLI_CHECK(f.call(*f.concordia, OperationNumber::LocalPrVerificationRecord, verification(kHead)) == number(ErrorCode::Forbidden));
    f.set("status", "merged");
    LAPILLI_CHECK(record(verification(kHead)) == number(ErrorCode::PrAlreadyMerged));
    f.set("status", "closed");
    LAPILLI_CHECK(record(verification(kHead)) == number(ErrorCode::PrNotOpen));
}

LAPILLI_TEST("a pull request that changes while its verification is recorded gives the reason of now") {
    Fixture f;
    f.writers.record_verification = [&f](const std::string&, const Record&) -> Record {
        f.set("headSha", std::string(40, 'c'));
        throw std::runtime_error("head SHA does not match");
    };
    f.open();
    LAPILLI_CHECK(f.call(*f.augur, OperationNumber::LocalPrVerificationRecord, verification(kHead)) == number(ErrorCode::StaleReview));
}

LAPILLI_TEST("the server stops while a read runs, without the reads that have not begun") {
    Fixture f;
    std::atomic<int> reads{0};
    std::latch running(8);
    f.queries.versions = [&](const std::string& service) -> Record {
        ++reads;
        running.count_down();
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        return {{"requested", service}, {"found", false}, {"services", Record::array()}};
    };
    f.open();
    Json::Array names;
    for (int i = 0; i < 32; ++i) names.emplace_back("s" + std::to_string(i));
    const Json params = Json::object({{"services", names}, {"ctx", context("c-1")}});
    LAPILLI_CHECK(f.concordia->call(f.request(*f.concordia, OperationNumber::ServiceVersionRead, params)).body.has_value());
    running.wait();
    f.link->stop();
    LAPILLI_CHECK(reads < 32);
}
