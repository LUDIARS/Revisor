// Domain: service-link
// The link between services with real nodes and keys thrown away after the run; only Cernere is a fake.
#include "wire/contract.hpp"
#include "wire/reads.hpp"
#include "wire/review_orders.hpp"
#include "wire/service_link.hpp"

#include "fake_cernere.hpp"

#include "lapilli/fs.hpp"
#include "lapilli/test/check.hpp"

#include <chrono>
#include <filesystem>
#include <iostream>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <vector>

using namespace revisor;
using portus::Json;
using Record = lapilli::Json;

namespace {

constexpr auto kList = static_cast<std::uint16_t>(wire::OperationNumber::LocalPrList);
constexpr auto kReport = static_cast<std::uint16_t>(wire::OperationNumber::LocalPrReportRead);
constexpr auto kRepositories = static_cast<std::uint16_t>(wire::OperationNumber::RepositoryList);
constexpr auto kRead = static_cast<std::uint16_t>(wire::OperationNumber::LocalPrRead);

Record pull_request(int number, const std::string& status, std::size_t body = 10) {
    const std::string two = (number < 10 ? "0" : "") + std::to_string(number);
    return {{"id", "pr-" + two},
            {"number", number},
            {"repository", "owner/name"},
            {"title", "題"},
            {"body", std::string(body, 'x')},
            {"status", status},
            {"checkStatus", "test_ok"},
            {"headSha", std::string(40, 'a')},
            {"createdAt", "2026-12-01T00:00:" + two + ".000Z"},
            {"updatedAt", "2026-12-02T00:00:" + two + ".000Z"},
            {"decision", {{"state", "auto_ok"}, {"riskScore", 12}}}};
}

struct Fixture {
    std::mutex mutex;
    std::string logged;
    Record records = Record::array();
    const test::ThrowawayKey key;
    test::FakeCernere cernere{key.fingerprint()};
    const std::string local_name = test::unique_name("revisor");
    std::unique_ptr<wire::ServiceLink> link;

    void open() {
        wire::ReadSources sources;
        sources.pull_requests = [this](const std::function<void(const Record&)>& reader) { reader(records); };
        sources.pull_request = [this](const std::string& id) -> Record {
            if (id == "broken") throw std::runtime_error("database is locked: /home/secret");
            for (const Record& record : records) {
                if (record["id"] == id) return record;
            }
            return nullptr;
        };
        sources.review_chain = [](const std::string& id) { return id == "pr-01" ? std::optional<std::string>("c-1") : std::nullopt; };
        sources.repositories = [] { return Record::array({{{"id", "r-1"}, {"repository", "owner/name"}, {"testCases", Record::array()}}}); };
        const wire::Log log = [this](const std::string& line) {
            const std::lock_guard lock(mutex);
            logged += line + "\n";
        };
        wire::ServiceLinkOptions options;
        options.config = {.private_key = key.pem(), .cernere_keys = {cernere.fingerprint()}, .cernere_url = "",
                          .client_id = cernere.client_id, .client_secret = cernere.client_secret};
        options.operations = wire::read_operations(std::move(sources), log);
        options.log = log;
        options.local_name = local_name;
        options.cernere_local_name = cernere.local_name;
        link = std::make_unique<wire::ServiceLink>(std::move(options));
    }
    std::unique_ptr<test::Caller> caller(const std::string& service, bool registered = true) {
        auto out = std::make_unique<test::Caller>(service, key.fingerprint(), local_name);
        if (registered) cernere.allow(service, out->key.fingerprint());
        return out;
    }
    celeritas::Outgoing request(const test::Caller& from, std::uint16_t operation, const Json& params) const {
        return {.operation = operation, .contract_version = wire::kContractVersion,
                .service_auth = cernere.token(from.service, "revisor", from.key.fingerprint()), .params = test::encoded(params)};
    }
};

int code(const celeritas::Answer& answer) { return answer.refused ? answer.refused->code : -1; }
int number(wire::ErrorCode value) { return static_cast<int>(value); }

} // namespace

LAPILLI_TEST("a registered service reads one pull request, without the analysis and the texts of the review") {
    Fixture f;
    Record record = pull_request(1, "open");
    record["anatomia"] = {{"quality", 1}};
    record["reviewerOutput"] = "long text";
    record["reviewReport"] = {{"version", 1}, {"attemptId", "try-1"}, {"headSha", "abc"},
                              {"entries", Record::array({{{"id", "final"}, {"kind", "stage"}, {"label", "結論"}, {"status", "passed"},
                                                          {"at", "2026-12-01T00:00:00.000Z"}, {"content", "long text"}}})}};
    record["ci"] = Record::array({{{"name", "unit"}, {"status", "passed"}, {"durationMs", 12.5}}});
    f.records.push_back(record);
    const auto concordia = f.caller("concordia");
    f.open();
    LAPILLI_CHECK(f.link->key_sha256() == f.key.fingerprint());

    const celeritas::Answer found = concordia->call_once_known(f.request(*concordia, kRead, Json::object({{"localPrId", "pr-01"}})));
    LAPILLI_CHECK(found.body.has_value());
    if (!found.body) return;
    const Json& body = *found.body;
    LAPILLI_CHECK(body.at("checkStatus") == Json("test_ok") && body.at("title") == Json("題"));
    LAPILLI_CHECK(body.at("decision").at("riskScore") == Json(12));
    LAPILLI_CHECK(body.at("ci").items().at(0).at("durationMs") == Json("12.5"));
    LAPILLI_CHECK(body.find("anatomia") == nullptr && body.find("reviewReport") == nullptr && body.find("reviewerOutput") == nullptr);
    LAPILLI_CHECK(body.at("reviewReportVersion") == Json(1));
    const Json& step = body.at("review").at("entries").items().at(0);
    LAPILLI_CHECK(body.at("review").at("attemptId") == Json("try-1") && step.at("status") == Json("passed") && step.find("content") == nullptr);
    LAPILLI_CHECK(body.at("reviewChain") == Json("c-1"));
    std::cout << "fixture read: checkStatus=" << body.at("checkStatus").dump() << " risk=" << body.at("decision").at("riskScore").dump()
              << " reviewChain=" << body.at("reviewChain").dump() << " step=" << step.at("status").dump() << '\n';

    const celeritas::Answer by_number = concordia->call(f.request(*concordia, kRead, Json::object({{"number", 1}})));
    LAPILLI_CHECK(by_number.body == found.body);
    LAPILLI_CHECK(code(concordia->call(f.request(*concordia, kRead, Json::object({{"number", 2}})))) == number(wire::ErrorCode::LocalPrNotFound));
    LAPILLI_CHECK(code(concordia->call(f.request(*concordia, kRead, Json::object({{"localPrId", "none"}})))) == number(wire::ErrorCode::LocalPrNotFound));

    const celeritas::Answer broken = concordia->call(f.request(*concordia, kRead, Json::object({{"localPrId", "broken"}})));
    LAPILLI_CHECK(code(broken) == number(wire::ErrorCode::Internal) && broken.refused->message.find("secret") == std::string::npos);
    const std::lock_guard lock(f.mutex);
    LAPILLI_CHECK(f.logged.find("database is locked") != std::string::npos);
}

LAPILLI_TEST("a report comes in parts that end between characters, and says when it is not there yet") {
    Fixture f;
    Record record = pull_request(1, "open");
    std::string text;
    for (int i = 0; i < 200'000; ++i) text += "審";
    record["reviewReport"] = {{"version", 1}, {"text", text}};
    record["anatomia"] = nullptr;
    f.records.push_back(record);
    const auto concordia = f.caller("concordia");
    f.open();
    const auto part = [&](Json params) {
        params.set("localPrId", "pr-01");
        return concordia->call_once_known(f.request(*concordia, kReport, params));
    };
    std::string all;
    Json params = Json::object({{"part", "review"}});
    int parts = 0;
    for (; parts < 9; ++parts) {
        const celeritas::Answer answer = part(params);
        LAPILLI_CHECK(answer.body && answer.body->at("headSha") == Json(std::string(40, 'a')) && answer.body->at("digest").as_string().size() == 64);
        if (!answer.body) return;
        LAPILLI_CHECK(answer.body->at("text").as_string().size() <= 256 * 1024);
        all += answer.body->at("text").as_string();
        const Json* next = answer.body->find("next");
        if (next == nullptr) break;
        params.set("offset", *next);
    }
    LAPILLI_CHECK(parts == 2 && Record::parse(all) == record["reviewReport"]);
    const celeritas::Answer early = part(Json::object({{"part", "anatomia"}}));
    LAPILLI_CHECK(code(early) == number(wire::ErrorCode::ReportNotReady) && early.refused->retryable);
    for (const Json& wrong : {Json::object({{"part", "all"}}), Json::object({{"part", "review"}, {"offset", 23}}), Json::object({{"part", "review"}, {"offset", 9'000'000}})}) {
        LAPILLI_CHECK(code(part(wrong)) == number(wire::ErrorCode::InvalidArgument));
    }
}

LAPILLI_TEST("the registered repositories are the records of the server") {
    Fixture f;
    const auto concordia = f.caller("concordia");
    f.open();
    const celeritas::Answer answer = concordia->call_once_known(f.request(*concordia, kRepositories, Json::object()));
    LAPILLI_CHECK(answer.body && answer.body->at("repositories").items().at(0).at("repository") == Json("owner/name"));
    LAPILLI_CHECK(code(concordia->call(f.request(*concordia, kRepositories, Json::object({{"extra", 1}})))) == number(wire::ErrorCode::InvalidArgument));
}

LAPILLI_TEST("the list comes newest first, filtered, in pages that end by count or by size") {
    Fixture f;
    for (int i = 1; i <= 9; ++i) f.records.push_back(pull_request(i, i % 3 == 0 ? "merged" : "open", 60 * 1024));
    const auto concordia = f.caller("concordia");
    const auto memoria = f.caller("memoria");
    f.open();
    const auto numbers = [](const celeritas::Answer& answer) {
        std::vector<int> out;
        if (answer.body) for (const Json& item : answer.body->at("items").items()) out.push_back(static_cast<int>(item.at("number").as_number()));
        return out;
    };
    const celeritas::Answer first = concordia->call_once_known(f.request(*concordia, kList, Json::object({{"view", "summary"}, {"limit", 4}})));
    LAPILLI_CHECK(numbers(first) == std::vector<int>({9, 8, 7, 6}));
    LAPILLI_CHECK(first.body && first.body->at("items").items().at(0).find("body") == nullptr);
    if (!first.body) return;
    const celeritas::Answer second = concordia->call(f.request(*concordia, kList, Json::object({{"view", "summary"}, {"cursor", first.body->at("next")}})));
    LAPILLI_CHECK(numbers(second) == std::vector<int>({5, 4, 3, 2, 1}));
    LAPILLI_CHECK(second.body && second.body->find("next") == nullptr);

    // 60 KiB each: a page ends by size.
    std::vector<int> all;
    Json params = Json::object();
    int pages = 0;
    while (pages < 9) {
        const celeritas::Answer page = concordia->call(f.request(*concordia, kList, params));
        for (const int found : numbers(page)) all.push_back(found);
        ++pages;
        if (!page.body || page.body->find("next") == nullptr) break;
        params = Json::object({{"cursor", page.body->at("next")}});
    }
    LAPILLI_CHECK(all == std::vector<int>({9, 8, 7, 6, 5, 4, 3, 2, 1}) && pages == 3);

    const celeritas::Answer merged = memoria->call_once_known(
        f.request(*memoria, kList, Json::object({{"view", "summary"}, {"state", "merged"}, {"updatedAfter", "2026-12-02T00:00:03.000Z"}})));
    LAPILLI_CHECK(numbers(merged) == std::vector<int>({9, 6}));
}

LAPILLI_TEST("a service that is not a caller, a wrong credential, version or params are refused by their own numbers") {
    Fixture f;
    const auto concordia = f.caller("concordia");
    const auto memoria = f.caller("memoria");
    f.open();
    LAPILLI_CHECK(code(memoria->call_once_known(f.request(*memoria, kRead, Json::object({{"number", 1}})))) == number(wire::ErrorCode::Forbidden));
    LAPILLI_CHECK(concordia->call_once_known(f.request(*concordia, kList, Json::object())).body.has_value());

    celeritas::Outgoing request = f.request(*concordia, kList, Json::object());
    const auto refuse_token = [&](const char* name, const std::string& token) {
        request.service_auth = token;
        const auto answer = concordia->call(request);
        std::cout << "request " << name << " code=" << code(answer) << '\n';
        LAPILLI_CHECK(!answer.body && code(answer) == number(wire::ErrorCode::Unauthenticated));
    };
    refuse_token("wrong-audience", f.cernere.token("concordia", "memoria", concordia->key.fingerprint()));
    refuse_token("wrong-caller", f.cernere.token("memoria", "revisor", concordia->key.fingerprint()));
    refuse_token("wrong-key", f.cernere.token("concordia", "revisor", memoria->key.fingerprint()));
    refuse_token("invalid-token", "v4.public.");
    request = f.request(*concordia, kList, Json::object());
    request.subject_auth = "someone";
    LAPILLI_CHECK(code(concordia->call(request)) == number(wire::ErrorCode::Unauthenticated));
    request = f.request(*concordia, kList, Json::object());
    request.contract_version = 2;
    LAPILLI_CHECK(code(concordia->call(request)) == number(wire::ErrorCode::VersionUnsupported));

    for (const Json& wrong : {Json::object({{"view", "small"}}), Json::object({{"state", "new"}}), Json::object({{"limit", 0}}), Json::object({{"limit", 201}}),
                              Json::object({{"updatedAfter", "yesterday"}}), Json::object({{"cursor", "x"}}), Json::object({{"extra", 1}})}) {
        LAPILLI_CHECK(code(concordia->call(f.request(*concordia, kList, wrong))) == number(wire::ErrorCode::InvalidArgument));
    }
    for (const Json& wrong : {Json::object(), Json::object({{"number", 1}, {"localPrId", "pr-01"}}), Json::object({{"number", "1"}})}) {
        LAPILLI_CHECK(code(concordia->call(f.request(*concordia, kRead, wrong))) == number(wire::ErrorCode::InvalidArgument));
    }
}

LAPILLI_TEST("a service that is not registered cannot connect, and one taken off the register is cut") {
    Fixture f;
    const auto concordia = f.caller("concordia");
    const auto stranger = f.caller("augur", false);
    f.open();
    LAPILLI_CHECK(concordia->call_once_known(f.request(*concordia, kList, Json::object())).body.has_value());
    const celeritas::Answer unknown = stranger->call(f.request(*stranger, kList, Json::object()));
    LAPILLI_CHECK(!unknown.body && !unknown.refused);
    f.cernere.revoke("concordia");
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    celeritas::Answer after = concordia->call(f.request(*concordia, kList, Json::object()));
    while (after.body && std::chrono::steady_clock::now() < until) after = concordia->call(f.request(*concordia, kList, Json::object()));
    LAPILLI_CHECK(!after.body);
}

LAPILLI_TEST("request negative: a signed expired token and an obsolete generation are refused even on a registered connection") {
    Fixture f;
    const auto caller = f.caller("concordia");
    f.open();
    auto request = f.request(*caller, kList, Json::object());
    LAPILLI_CHECK(caller->call_once_known(request).body.has_value());
    const auto reject = [&](const char* reason, std::int64_t issued, int generation) {
        request.service_auth = f.cernere.token(caller->service, "revisor", caller->key.fingerprint(), issued, generation);
        const auto answer = caller->call(request);
        std::cout << "request " << reason << " code=" << code(answer) << '\n';
        LAPILLI_CHECK(!answer.body && answer.refused && !answer.refused->retryable && code(answer) == number(wire::ErrorCode::Unauthenticated));
    };
    reject("expired", portus::now_ms() - 1800000, 1);
    reject("wrong-generation", portus::now_ms(), 2);
}

LAPILLI_TEST("local admission: the transport, issuer and live registration must agree on every state or review call") {
    const test::ThrowawayKey issuer, other_issuer, old_peer, new_peer;
    const std::string worker = "concordia_worker_office";
    const std::string old_key = old_peer.fingerprint(), new_key = new_peer.fingerprint();
    portus::ServiceTrust trust(wire::kOwnService);
    const auto publish = [&](const std::string& key, int generation, bool inbound) {
        portus::ServiceRegister view;
        view.signing_keys.push_back({"v1", issuer.public_key()});
        if (!key.empty()) view.peers.push_back({.service = worker, .keys = {key}, .generation = generation, .inbound = inbound});
        LAPILLI_CHECK(trust.replace(std::move(view)));
    };
    const auto now = portus::now_ms();
    const auto credential = [&](const test::ThrowawayKey& signer, const std::string& key, int generation, std::int64_t issued) {
        return signer.sign(Json::object({{"kind", "service"}, {"sub", worker}, {"aud", "revisor"}, {"cnf", Json::object({{"spki", key}})},
                                         {"gen", generation}, {"iat", portus::iso_time(issued)}, {"exp", portus::iso_time(issued + 900000)}}).dump());
    };
    celeritas::Credentials call{.operation = kList, .contract_version = wire::kContractVersion, .route = celeritas::Route::Local,
                                .connected_service = worker, .connected_key = old_key, .service_auth = credential(issuer, old_key, 1, now)};
    const auto admitted = [&] { return wire::verify_local_caller(trust, {worker}, call); };
    LAPILLI_CHECK(!admitted());
    publish(old_key, 1, true);
    LAPILLI_CHECK(admitted().value().service == worker);
    call.route = celeritas::Route::Remote;
    for (const auto op : {wire::OperationNumber::StateWait, wire::OperationNumber::LocalPrList, wire::OperationNumber::LocalPrRead,
                          wire::OperationNumber::LocalPrSubmit, wire::OperationNumber::LocalPrReview}) {
        call.operation = static_cast<std::uint16_t>(op);
        LAPILLI_CHECK(!admitted());
    }
    call.route = celeritas::Route::Local;
    call.operation = kList;
    call.service_auth = credential(other_issuer, old_key, 1, now);
    LAPILLI_CHECK(!admitted());
    call.service_auth = credential(issuer, old_key, 1, now - 1800000);
    LAPILLI_CHECK(!admitted());
    call.service_auth = credential(issuer, old_key, 1, now);
    publish(old_key, 1, false);
    LAPILLI_CHECK(!admitted());
    publish("", 1, false);
    LAPILLI_CHECK(!admitted());
    publish(old_key, 2, true);
    LAPILLI_CHECK(!admitted());
    publish(new_key, 2, true);
    call.service_auth = credential(issuer, new_key, 2, now);
    LAPILLI_CHECK(!admitted());
    call.connected_key = new_key;
    LAPILLI_CHECK(admitted().value().service == worker);
}

LAPILLI_TEST("local admission: a verified worker cannot submit or order a review") {
    const auto dir = std::filesystem::temp_directory_path() / test::unique_name("revisor-admission");
    std::filesystem::create_directory(dir);
    {
        const std::string path = lapilli::fs::to_utf8(dir / "state.db");
        wire::ChainLedger ledger(path);
        chain::ReviewJournal journal(path);
        wire::ReviewOrders orders({}, ledger, journal, [](const std::string&) {});
        const auto entrances = orders.entrances();
        LAPILLI_CHECK(entrances.size() == 2);
        for (const auto& entrance : entrances) {
            const auto denied = entrance.check({.caller = {.service = "concordia_worker_office"}, .params = Json::object()});
            LAPILLI_CHECK(denied && denied->code == number(wire::ErrorCode::Forbidden) && !denied->retryable);
        }
        LAPILLI_CHECK(ledger.load().empty());
    }
    std::filesystem::remove_all(dir);
}
