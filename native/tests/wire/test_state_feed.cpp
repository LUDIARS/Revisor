// Domain: service-link
// Waiting for a change: what the position tells, when an answer comes, and who may ask.
#include "worker/review_basis.hpp"
#include "wire/basis_source.hpp"
#include "wire/link_host.hpp"
#include "wire/state_feed.hpp"

#include "fake_cernere.hpp"

#include "lapilli/fs.hpp"
#include "lapilli/test/check.hpp"

#include <chrono>
#include <filesystem>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

using namespace revisor;
using namespace std::chrono_literals;
using portus::Json;
using Record = lapilli::Json;
using wire::ErrorCode;
using wire::OperationNumber;
using wire::StateFeed;
using wire::StateMark;

namespace {

constexpr wire::StateFeedTimes kQuick{.longest = 200ms, .look_every = 5ms};

struct Marks {
    std::mutex mutex;
    StateMark now{.records = "1", .rules = "a"};

    void records(const std::string& value) {
        const std::lock_guard lock(mutex);
        now.records = value;
    }
    void rules(const std::string& value) {
        const std::lock_guard lock(mutex);
        now.rules = value;
    }
    auto reader() {
        return [this] {
            const std::lock_guard lock(mutex);
            return now;
        };
    }
};

struct Linked {
    std::mutex mutex;
    Record settings{{"autoMergeRiskThreshold", 15}};
    Record tests = Record::array({{{"name", "unit"}, {"command", "ctest"}}});
    std::int64_t version = 1;
    Record record{{"id", "pr-1"}, {"number", 7}, {"repository", "Example/Free"}, {"status", "open"}, {"checkStatus", "test_ok"},
                  {"createdAt", "2026-12-26T00:00:00.000Z"}, {"updatedAt", "2026-12-26T00:00:00.000Z"}};
    const std::filesystem::path directory = std::filesystem::temp_directory_path() / test::unique_name("revisor-state-feed");
    const test::ThrowawayKey key;
    test::FakeCernere cernere{key.fingerprint()};
    const std::string local_name = test::unique_name("revisor");
    const std::unique_ptr<test::Caller> worker = caller("concordia_worker_office");
    const std::unique_ptr<test::Caller> memoria = caller("memoria");
    std::unique_ptr<wire::LinkHost> link;

    Linked() {
        std::filesystem::create_directories(directory);
        const auto basis = std::make_shared<wire::BasisSource>(wire::BasisSource::Sources{
            .settings = [this] { return locked(settings); },
            .records_version = [this] { return Record(locked(version)); },
            .repositories = [this] { return Record::array({{{"repository", "Example/Free"}, {"testCases", locked(tests)}}}); },
        });
        wire::LinkHostOptions options;
        options.config = {.private_key = key.pem(), .cernere_keys = {cernere.fingerprint()}, .cernere_url = "",
                          .client_id = cernere.client_id, .client_secret = cernere.client_secret, .workers = {"concordia_worker_office"}};
        options.state_path = lapilli::fs::to_utf8(directory / "revisor.db");
        options.log = [](const std::string&) {};
        options.reads.pull_requests = [this](const std::function<void(const Record&)>& reader) { reader(Record::array({locked(record)})); };
        options.reads.pull_request = [this](const std::string& id) { return id == "pr-1" ? locked(record) : Record(nullptr); };
        options.reads.review_chain = [](const std::string&) { return std::nullopt; };
        options.reads.basis_in_force = [basis] { return basis->in_force(); };
        options.state_mark = [basis] { return basis->mark(); };
        options.state_times = {.longest = 300ms, .look_every = 10ms};
        options.local_name = local_name;
        options.cernere_local_name = cernere.local_name;
        link = std::make_unique<wire::LinkHost>(std::move(options));
        (void)worker->call_once_known(request(*worker, OperationNumber::LocalPrList, Json::object()));
    }
    ~Linked() {
        link.reset();
        std::error_code ignored;
        std::filesystem::remove_all(directory, ignored);
    }

    template <class T>
    T locked(const T& value) {
        const std::lock_guard lock(mutex);
        return value;
    }
    void change(const std::function<void()>& write) {
        const std::lock_guard lock(mutex);
        write();
    }
    std::unique_ptr<test::Caller> caller(const std::string& service) {
        auto out = std::make_unique<test::Caller>(service, key.fingerprint(), local_name);
        cernere.allow(service, out->key.fingerprint());
        return out;
    }
    celeritas::Outgoing request(const test::Caller& from, OperationNumber operation, const Json& params) const {
        return {.operation = static_cast<std::uint16_t>(operation), .contract_version = 1,
                .service_auth = cernere.token(from.service, "revisor", from.key.fingerprint()), .params = test::encoded(params)};
    }
    /** The body, or the number of the refusal. */
    Json call(const test::Caller& from, OperationNumber operation, const Json& params) const {
        const celeritas::Answer answer = from.call_once_known(request(from, operation, params));
        if (answer.refused) return static_cast<int>(answer.refused->code);
        return answer.body.value_or(answer.reason);
    }
    Json wait(const Json& before) const {
        return call(*worker, OperationNumber::StateWait, Json::object({{"epoch", before.at("epoch")}, {"position", before.at("position")}}));
    }
};

Json number(ErrorCode value) { return static_cast<int>(value); }

} // namespace

LAPILLI_TEST("without a position everything is to be read, and with it only a change is an answer at once") {
    Marks marks;
    StateFeed feed(marks.reader(), kQuick);
    const auto first = feed.wait(std::nullopt, 0);
    LAPILLI_CHECK(first.resync);
    const auto begun = std::chrono::steady_clock::now();
    const auto quiet = feed.wait(first.epoch, first.position);
    LAPILLI_CHECK(std::chrono::steady_clock::now() - begun >= kQuick.longest);
    LAPILLI_CHECK_EQ(quiet.position, first.position);
    LAPILLI_CHECK(!quiet.resync);

    // While nobody waited.
    marks.records("2");
    const auto changed = feed.wait(quiet.epoch, quiet.position);
    LAPILLI_CHECK(changed.position > quiet.position);
    LAPILLI_CHECK(!changed.resync);
}

LAPILLI_TEST("a change ends the wait, and one position is told of several changes") {
    Marks marks;
    StateFeed feed(marks.reader(), {.longest = 20s, .look_every = 5ms});
    const auto first = feed.wait(std::nullopt, 0);
    auto waiting = std::async(std::launch::async, [&] { return feed.wait(first.epoch, first.position); });
    LAPILLI_CHECK(waiting.wait_for(50ms) == std::future_status::timeout);
    marks.records("2");
    LAPILLI_CHECK(waiting.wait_for(10s) == std::future_status::ready);
    LAPILLI_CHECK_EQ(waiting.get().position, first.position + 1);
}

LAPILLI_TEST("another rule changes how every record reads, so all is read anew, by each caller once") {
    Marks marks;
    StateFeed feed(marks.reader(), kQuick);
    const auto first = feed.wait(std::nullopt, 0);
    marks.rules("b");
    const auto ruled = feed.wait(first.epoch, first.position);
    LAPILLI_CHECK(ruled.resync);
    marks.records("2");
    LAPILLI_CHECK(!feed.wait(ruled.epoch, ruled.position).resync);
    // A caller that was away for both is behind the rules.
    LAPILLI_CHECK(feed.wait(first.epoch, first.position).resync);
}

LAPILLI_TEST("the position of another start, or one that was never given, is worth nothing") {
    Marks marks;
    StateFeed before(marks.reader(), kQuick);
    StateFeed after(marks.reader(), kQuick);
    const auto old = before.wait(std::nullopt, 0);
    const auto answer = after.wait(old.epoch, old.position);
    LAPILLI_CHECK(answer.resync);
    LAPILLI_CHECK(answer.epoch != old.epoch);
    LAPILLI_CHECK(after.wait(answer.epoch, answer.position + 5).resync);
}

LAPILLI_TEST("closing ends the waits") {
    Marks marks;
    StateFeed feed(marks.reader(), {.longest = 60s, .look_every = 30s});
    const auto first = feed.wait(std::nullopt, 0);
    auto waiting = std::async(std::launch::async, [&]() -> int {
        try {
            (void)feed.wait(first.epoch, first.position);
        } catch (const wire::Refused& refused) {
            return static_cast<int>(refused.code);
        }
        return 0;
    });
    LAPILLI_CHECK(waiting.wait_for(50ms) == std::future_status::timeout);
    feed.close();
    LAPILLI_CHECK(waiting.wait_for(10s) == std::future_status::ready);
    LAPILLI_CHECK_EQ(waiting.get(), static_cast<int>(ErrorCode::Busy));
}

LAPILLI_TEST("a worker of Concordia waits, reads, and may do nothing else; another service may not wait") {
    Linked f;
    const Json first = f.call(*f.worker, OperationNumber::StateWait, Json::object());
    LAPILLI_CHECK(first.at("resync") == Json(true));
    LAPILLI_CHECK(f.call(*f.worker, OperationNumber::LocalPrRead, Json::object({{"localPrId", "pr-1"}})).at("id") == Json("pr-1"));
    for (const OperationNumber shut : {OperationNumber::LocalPrReportRead, OperationNumber::RepositoryList, OperationNumber::LocalPrPromote,
                                       OperationNumber::LocalPrClose, OperationNumber::LocalPrVerificationRecord}) {
        LAPILLI_CHECK(f.call(*f.worker, shut, Json::object()) == number(ErrorCode::Forbidden));
    }
    for (const OperationNumber shut : {OperationNumber::LocalPrSubmit, OperationNumber::LocalPrReview, OperationNumber::LocalPrMerge}) {
        const Json refused = f.worker->follow(static_cast<std::uint16_t>(shut), Json::object({{"localPrId", "pr-1"}}), "c-1",
                                              [&] { return f.cernere.token(f.worker->service, "revisor", f.worker->key.fingerprint()); });
        LAPILLI_CHECK(refused == Json::object({{"code", number(ErrorCode::Forbidden)}}));
    }
    LAPILLI_CHECK(f.call(*f.memoria, OperationNumber::StateWait, Json::object()) == number(ErrorCode::Forbidden));
}

LAPILLI_TEST("half a position and an unknown member are refused") {
    Linked f;
    for (const Json& params : {Json::object({{"epoch", "e"}}), Json::object({{"position", 1}}), Json::object({{"epoch", "e"}, {"position", 0}}),
                               Json::object({{"since", 1}})}) {
        LAPILLI_CHECK(f.call(*f.worker, OperationNumber::StateWait, params) == number(ErrorCode::InvalidArgument));
    }
}

LAPILLI_TEST("names that only look like a worker are none") {
    for (const char* name : {"concordia_worker_", "concordia_worker", "concordia_workerx", "xconcordia_worker_a", "concordia_worker_A", "concordia_worker_a/b",
                             "concordia-worker-office", "concordia_worker_office-1"}) {
        LAPILLI_CHECK(!cli::is_worker_name(name));
    }
    LAPILLI_CHECK(!cli::is_worker_name("concordia_worker_" + std::string(34, 'a')));
    LAPILLI_CHECK(cli::is_worker_name("concordia_worker_" + std::string(33, 'a')));
    LAPILLI_CHECK(cli::is_worker_name("concordia_worker_office_1"));
}

LAPILLI_TEST("a record tells under which rules and tests it was reviewed, beside those in force") {
    Linked f;
    const auto read = [&] { return f.call(*f.worker, OperationNumber::LocalPrRead, Json::object({{"localPrId", "pr-1"}})); };
    LAPILLI_CHECK(read().at("reviewBasis").is_null());
    const std::string tests = worker::test_definition_version(&f.tests);
    const std::string policy = worker::review_policy_version(f.settings);
    f.change([&] { f.record["reviewBasis"] = {{"attemptId", "job-1"}, {"testDefinitionVersion", tests}, {"reviewPolicyVersion", policy}}; });
    const Json first = f.call(*f.worker, OperationNumber::StateWait, Json::object());
    LAPILLI_CHECK(read().at("reviewBasis").at("testDefinitionVersion") == read().at("basisInForce").at("testDefinitionVersion"));
    LAPILLI_CHECK(read().at("reviewBasis").at("reviewPolicyVersion") == read().at("basisInForce").at("reviewPolicyVersion"));

    // The definition of the tests changes: no pull request was written, and still all of them read differently.
    f.change([&] {
        f.tests.push_back({{"name", "lint"}, {"command", "lint"}});
        ++f.version;
    });
    const Json second = f.wait(first);
    LAPILLI_CHECK(second.at("resync") == Json(true));
    LAPILLI_CHECK(read().at("reviewBasis").at("testDefinitionVersion") != read().at("basisInForce").at("testDefinitionVersion"));

    // The threshold: the same review, decided anew.
    f.change([&] { f.settings["autoMergeRiskThreshold"] = 40; });
    const Json third = f.wait(second);
    LAPILLI_CHECK(third.at("resync") == Json(true));
    LAPILLI_CHECK(read().at("reviewBasis").at("reviewPolicyVersion") == read().at("basisInForce").at("reviewPolicyVersion"));
    const Json listed = f.call(*f.worker, OperationNumber::LocalPrList, Json::object({{"view", "summary"}}));
    LAPILLI_CHECK(listed.at("items").items().at(0).at("basisInForce") == read().at("basisInForce"));

    // A write of a record alone.
    f.change([&] { ++f.version; });
    const Json fourth = f.wait(third);
    LAPILLI_CHECK(fourth.at("position") != third.at("position"));
    LAPILLI_CHECK(fourth.at("resync") == Json(false));
}

LAPILLI_TEST("the link stops at once while a worker waits") {
    Linked f;
    const Json first = f.call(*f.worker, OperationNumber::StateWait, Json::object());
    auto waiting = std::async(std::launch::async, [&] { return f.wait(first); });
    std::this_thread::sleep_for(50ms);
    const auto begun = std::chrono::steady_clock::now();
    f.link->stop();
    LAPILLI_CHECK(std::chrono::steady_clock::now() - begun < 5s);
    f.link.reset();
    // Refused as busy, or the connection went first and the caller gives up looking for it.
    (void)waiting.wait_for(20s);
}
