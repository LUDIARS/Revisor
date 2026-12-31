// Domain: service-link
// Two organizations registered at one Cernere. Both have keys and credentials that the same issuer vouches for; only
// those of the organization of this Revisor get in, to read the state as well as to order a review. The nodes, the keys,
// the signatures and the state DB are real; Cernere and the reviews are not.
#include "wire/link_host.hpp"

#include "fake_cernere.hpp"

#include "lapilli/fs.hpp"
#include "lapilli/test/check.hpp"

#include <atomic>
#include <chrono>
#include <filesystem>
#include <iostream>
#include <memory>
#include <string>
#include <utility>
#include <vector>

using namespace revisor;
using namespace std::chrono_literals;
using portus::Json;
using Record = lapilli::Json;
using wire::ErrorCode;
using wire::OperationNumber;

namespace {

constexpr const char* kWorkerA = "concordia_worker_org_a";
constexpr const char* kWorkerB = "concordia_worker_org_b";
constexpr const char* kControlB = "concordia_org_b";

const std::vector<std::pair<OperationNumber, Json>> kReads{
    {OperationNumber::StateWait, Json::object()},
    {OperationNumber::LocalPrList, Json::object()},
    {OperationNumber::LocalPrRead, Json::object({{"localPrId", "pr-1"}})},
};

Json ordered(Json params, const std::string& chain) {
    params.set("ctx", Json::object({{"chain", chain}, {"call", "1"}, {"unitLimit", 64}, {"waitMs", 100}}));
    return params;
}
/** What orders a review: the submission and the review of a pull request that is there. */
std::vector<std::pair<OperationNumber, Json>> orders(const std::string& chain) {
    return {
        {OperationNumber::LocalPrSubmit, ordered(Json::object({{"repository", "Example/Free"}, {"headRef", "feat/ready"}, {"title", "読み取りを足す"},
                                                               {"body", "## 実装内容\n- 変更\n\n## 受け入れ条件\n- 動く"}}), chain)},
        {OperationNumber::LocalPrReview, ordered(Json::object({{"localPrId", "pr-1"}}), chain + "-again")},
    };
}

struct World {
    std::atomic<int> ordered_reviews{0};
    Record record{{"id", "pr-1"}, {"number", 7}, {"repository", "Example/Free"}, {"status", "open"}, {"checkStatus", "test_ok"}, {"jobId", nullptr},
                  {"headSha", std::string(40, 'a')}, {"baseSha", std::string(40, 'b')}, {"createdAt", "2026-12-26T00:00:00.000Z"},
                  {"updatedAt", "2026-12-26T00:00:00.000Z"}};
    const std::filesystem::path directory = std::filesystem::temp_directory_path() / test::unique_name("revisor-two-orgs");
    const test::ThrowawayKey key;
    test::FakeCernere cernere{key.fingerprint()};
    const std::string local_name = test::unique_name("revisor");
    const std::unique_ptr<test::Caller> control_a = service("concordia");
    const std::unique_ptr<test::Caller> worker_a = service(kWorkerA);
    const std::unique_ptr<test::Caller> control_b = service(kControlB);
    const std::unique_ptr<test::Caller> worker_b = service(kWorkerB);
    std::unique_ptr<wire::LinkHost> link;

    explicit World(std::vector<std::string> workers = {kWorkerA}) {
        std::filesystem::create_directories(directory);
        pair(*control_a);
        pair(*worker_a);
        wire::LinkHostOptions options;
        options.config = {.private_key = key.pem(), .cernere_keys = {cernere.fingerprint()}, .cernere_url = "", .client_id = cernere.client_id,
                          .client_secret = cernere.client_secret, .workers = std::move(workers)};
        options.state_path = lapilli::fs::to_utf8(directory / "revisor.db");
        options.log = [](const std::string&) {};
        options.reads.pull_requests = [this](const std::function<void(const Record&)>& reader) { reader(Record::array({record})); };
        options.reads.review_chain = [](const std::string&) { return std::nullopt; };
        options.reads.pull_request = options.merges.pull_request = options.reviews.pull_request =
            [this](const std::string& id) { return id == "pr-1" ? record : Record(nullptr); };
        options.merges.merging = [](const std::string&) { return false; };
        options.merges.merge = [](const std::string&, const Record&, merge::MergeProgress&) { return Record(); };
        options.reviews.fast_lane = [] {};
        options.reviews.admit = [](const Record&) {};
        options.reviews.submit = [this](const Record&) { return ++ordered_reviews, record; };
        options.reviews.retry = [this](const std::string&, const Record&) { return ++ordered_reviews, record; };
        options.state_mark = [] { return wire::StateMark{.records = "1", .rules = "a"}; };
        options.state_times = {.longest = 200ms, .look_every = 10ms};
        options.local_name = local_name;
        options.cernere_local_name = cernere.local_name;
        link = std::make_unique<wire::LinkHost>(std::move(options));
        LAPILLI_CHECK(worker_a->call_once_known(request(*worker_a, kReads[1])).body.has_value());
    }
    ~World() {
        link.reset();
        std::error_code ignored;
        std::filesystem::remove_all(directory, ignored);
    }
    World(const World&) = delete;
    World& operator=(const World&) = delete;

    std::unique_ptr<test::Caller> service(const std::string& name) const { return std::make_unique<test::Caller>(name, key.fingerprint(), local_name); }
    /** What an administrator of Cernere does to let a service call this Revisor. */
    void pair(const test::Caller& from) { cernere.allow(from.service, from.key.fingerprint()); }
    /** The register with all the pairs made so far has reached the link: a service paired after them can call. */
    void settle() {
        const auto last = service("memoria");
        pair(*last);
        LAPILLI_CHECK(last->call_once_known(request(*last, kReads[1])).body.has_value());
    }
    /** With a credential that the one issuer signed for this caller, this key and this Revisor. */
    celeritas::Outgoing request(const test::Caller& from, const std::pair<OperationNumber, Json>& what) const {
        return {.operation = static_cast<std::uint16_t>(what.first), .contract_version = 1,
                .service_auth = cernere.token(from.service, "revisor", from.key.fingerprint()), .params = test::encoded(what.second)};
    }
    void no_way_in(const test::Caller& from, const char* chain) const {
        auto every = orders(chain);
        every.insert(every.end(), kReads.begin(), kReads.end());
        for (const auto& what : every) {
            const celeritas::Answer answer = from.call(request(from, what));
            LAPILLI_CHECK(!answer.body && !answer.refused);
        }
    }
};

} // namespace

LAPILLI_TEST("two organizations of one issuer: ours reads the state and orders reviews") {
    World world;
    for (const auto& what : kReads) LAPILLI_CHECK(world.worker_a->call(world.request(*world.worker_a, what)).body.has_value());
    std::cout << "org-a worker reads\n";
    int done = 0;
    for (const auto& what : orders("a")) {
        LAPILLI_CHECK(world.control_a->call_once_known(world.request(*world.control_a, what)).body.has_value());
        ++done;
        for (int i = 0; i < 1000 && world.ordered_reviews < done; ++i) std::this_thread::sleep_for(5ms);
        LAPILLI_CHECK_EQ(world.ordered_reviews.load(), done);
    }
    std::cout << "org-a control submits\n";
}

LAPILLI_TEST("two organizations of one issuer: the other one has no way in while Cernere has no pair for it") {
    World world;
    world.no_way_in(*world.worker_b, "b-worker");
    world.no_way_in(*world.control_b, "b-control");
    LAPILLI_CHECK_EQ(world.ordered_reviews.load(), 0);
    std::cout << "org-b same issuer unpaired: no way in\n";
}

LAPILLI_TEST("two organizations of one issuer: a pair made by mistake does not let the other one in") {
    World world;
    world.pair(*world.worker_b);
    world.pair(*world.control_b);
    world.settle();
    world.no_way_in(*world.worker_b, "b-worker");
    std::cout << "org-b worker paired by mistake: no way in\n";
    auto every = orders("b-control");
    every.insert(every.end(), kReads.begin(), kReads.end());
    for (const auto& what : every) {
        const celeritas::Answer answer = world.control_b->call_once_known(world.request(*world.control_b, what));
        LAPILLI_CHECK(!answer.body && answer.refused && answer.refused->code == static_cast<std::uint16_t>(ErrorCode::Forbidden) && !answer.refused->retryable);
    }
    LAPILLI_CHECK_EQ(world.ordered_reviews.load(), 0);
    std::cout << "org-b control paired by mistake: refused\n";
    // Ours goes on.
    LAPILLI_CHECK(world.worker_a->call(world.request(*world.worker_a, kReads[2])).body.has_value());
}

// Without this one the refusals above could come from anything: the same key, credential and pair get in once the
// configuration names the worker.
LAPILLI_TEST("two organizations of one issuer: naming the worker here is what makes the difference") {
    World world({kWorkerA, kWorkerB});
    world.pair(*world.worker_b);
    world.settle();
    for (const auto& what : kReads) LAPILLI_CHECK(world.worker_b->call_once_known(world.request(*world.worker_b, what)).body.has_value());
    std::cout << "control case, org-b worker named here: reads\n";
    for (const auto& what : orders("b-worker")) {
        const celeritas::Answer answer = world.worker_b->call(world.request(*world.worker_b, what));
        LAPILLI_CHECK(!answer.body && answer.refused && answer.refused->code == static_cast<std::uint16_t>(ErrorCode::Forbidden));
    }
    LAPILLI_CHECK_EQ(world.ordered_reviews.load(), 0);
}

LAPILLI_TEST("each request is checked against the names, whatever the connection was let in as") {
    const test::ThrowawayKey issuer, key_a, key_b;
    portus::ServiceTrust trust(wire::kOwnService);
    portus::ServiceRegister view;
    view.signing_keys.push_back({"v1", issuer.public_key()});
    for (const auto& [name, key] : {std::pair{kWorkerA, &key_a}, std::pair{kWorkerB, &key_b}}) {
        view.peers.push_back({.service = name, .keys = {key->fingerprint()}, .generation = 1, .inbound = true});
    }
    LAPILLI_CHECK(trust.replace(std::move(view)));
    const auto credential = [&](const char* caller, const test::ThrowawayKey& key, const char* audience) {
        const auto now = portus::now_ms();
        return issuer.sign(Json::object({{"kind", "service"}, {"sub", caller}, {"aud", audience}, {"cnf", Json::object({{"spki", key.fingerprint()}})},
                                         {"gen", 1}, {"iat", portus::iso_time(now)}, {"exp", portus::iso_time(now + 900000)}}).dump());
    };
    const auto admitted = [&](const char* caller, const test::ThrowawayKey& key, const std::string& auth) {
        for (const OperationNumber operation : {OperationNumber::StateWait, OperationNumber::LocalPrList, OperationNumber::LocalPrSubmit, OperationNumber::LocalPrReview}) {
            const celeritas::Credentials call{.operation = static_cast<std::uint16_t>(operation), .contract_version = wire::kContractVersion,
                                              .route = celeritas::Route::Local, .connected_service = caller, .connected_key = key.fingerprint(), .service_auth = auth};
            if (wire::verify_local_caller(trust, {kWorkerA}, call)) return true;
        }
        return false;
    };
    LAPILLI_CHECK(admitted(kWorkerA, key_a, credential(kWorkerA, key_a, "revisor")));
    // A good credential of the other organization, one of ours in its hands, and one for a service of its own.
    LAPILLI_CHECK(!admitted(kWorkerB, key_b, credential(kWorkerB, key_b, "revisor")));
    LAPILLI_CHECK(!admitted(kWorkerB, key_b, credential(kWorkerA, key_a, "revisor")));
    LAPILLI_CHECK(!admitted(kWorkerA, key_b, credential(kWorkerA, key_a, "revisor")));
    LAPILLI_CHECK(!admitted(kWorkerA, key_a, credential(kWorkerA, key_a, "revisor_org_b")));
}
