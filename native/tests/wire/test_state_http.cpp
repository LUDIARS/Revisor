// Domain: service-link
// The state over the loopback HTTP API: who gets an answer, that nothing can be written there, and what a wait does.
#include "server/request_handler.hpp"
#include "wire/state_http.hpp"

#include "lapilli/json.hpp"
#include "lapilli/test/check.hpp"

#include <atomic>
#include <chrono>
#include <future>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

using namespace revisor;
using namespace std::chrono_literals;
using Record = lapilli::Json;

namespace {

constexpr const char* kWait = "/v1/state/wait";
constexpr const char* kList = "/v1/state/local-prs";

/** The services of the other routes: none is reached from here. */
struct NoServices final : server::Services {
    std::atomic<int> calls{0};
    bool has(std::string_view) override { return false; }
    Record call(std::string_view, const Record&, std::string*) override {
        ++calls;
        return nullptr;
    }
};

struct World {
    std::mutex mutex;
    wire::StateMark mark{.records = "1", .rules = "a"};
    Record records = Record::array();
    bool broken = false;
    std::vector<std::string> logs;
    NoServices services;
    wire::StateHttp state;
    server::RequestRouter router;

    explicit World(std::chrono::milliseconds longest = 200ms)
        : state({.reads = reads(), .state_mark = [this] {
                     const std::lock_guard lock(mutex);
                     return mark;
                 }, .log = [this](const std::string& line) { logs.push_back(line); }, .times = {.longest = longest, .look_every = 5ms}}),
          router(services, options()) {
        for (int i = 1; i <= 3; ++i) {
            const std::string at = "2026-12-30T00:00:0" + std::to_string(i) + ".000Z";
            records.push_back({{"id", "pr-" + std::to_string(i)}, {"number", i}, {"repository", "Example/Free"}, {"status", i == 1 ? "merged" : "open"},
                               {"checkStatus", "test_ok"}, {"createdAt", at}, {"updatedAt", at}, {"decision", {{"riskScore", 12.5}}},
                               {"reviewerOutput", "本文"}, {"reviewBasis", {{"attemptId", "job-1"}, {"reviewPolicyVersion", "0123456789abcdef"}}}});
        }
    }
    wire::ReadSources reads() {
        wire::ReadSources out;
        out.pull_requests = [this](const std::function<void(const Record&)>& reader) {
            if (broken) throw std::runtime_error("/secret/place cannot be read");
            reader(records);
        };
        out.basis_in_force = [] { return [](const std::string&) { return Record{{"reviewPolicyVersion", "fedcba9876543210"}}; }; };
        return out;
    }
    server::RequestHandlerOptions options() {
        server::RequestHandlerOptions out;
        // Nothing is configured there, so a request that needs the workflow token gets no further.
        out.env = cli::Env({{"REVISOR_CONFIG_PATH", "/none/config.json"}, {"REVISOR_KEY_PATH", "/none/config.key"}});
        out.state = state.port();
        return out;
    }
    server::HttpResponse ask(const std::string& path, server::HeaderList headers = {}, const std::string& method = "GET", const std::string& from = "127.0.0.1") {
        headers.insert(headers.begin(), {"Host", "127.0.0.1:4240"});
        server::HttpRequest request{.method = method, .url = path, .raw_headers = std::move(headers), .body = {}, .remote_address = from};
        return router.handle(request);
    }
    Record read(const std::string& path) {
        const auto answer = ask(path);
        LAPILLI_CHECK_EQ(answer.status, 200);
        return Record::parse(answer.body);
    }
    static std::string after(const Record& place) {
        return std::string(kWait) + "?epoch=" + place.at("epoch").get<std::string>() + "&position=" + std::to_string(place.at("position").get<int>());
    }
};

} // namespace

LAPILLI_TEST("a program of this machine reads the list and the versions without a key, a page at a time") {
    World w;
    const Record all = w.read(kList);
    LAPILLI_CHECK_EQ(all.at("items").size(), std::size_t{3});
    const Record& newest = all.at("items").at(0);
    LAPILLI_CHECK_EQ(newest.at("id").get<std::string>(), std::string("pr-3"));
    LAPILLI_CHECK_EQ(newest.at("reviewBasis").at("reviewPolicyVersion").get<std::string>(), std::string("0123456789abcdef"));
    LAPILLI_CHECK_EQ(newest.at("basisInForce").at("reviewPolicyVersion").get<std::string>(), std::string("fedcba9876543210"));
    LAPILLI_CHECK_EQ(newest.at("decision").at("riskScore").get<std::string>(), std::string("12.5")); // as the link carries it
    LAPILLI_CHECK(!newest.contains("reviewerOutput"));

    LAPILLI_CHECK_EQ(w.read(std::string(kList) + "?state=open").at("items").size(), std::size_t{2});
    LAPILLI_CHECK_EQ(w.read(std::string(kList) + "?updatedAfter=2026-12-30T00%3A00%3A02.000Z").at("items").size(), std::size_t{1});
    const Record page = w.read(std::string(kList) + "?limit=2");
    LAPILLI_CHECK_EQ(page.at("items").size(), std::size_t{2});
    std::string cursor = page.at("next").get<std::string>();
    cursor.replace(cursor.find('|'), 1, "%7C");
    const Record rest = w.read(std::string(kList) + "?limit=2&cursor=" + cursor);
    LAPILLI_CHECK_EQ(rest.at("items").at(0).at("id").get<std::string>(), std::string("pr-1"));
    LAPILLI_CHECK(!rest.contains("next"));
}

LAPILLI_TEST("a change ends the wait, and without one the same position comes back") {
    World w(20s);
    const Record first = w.read(kWait);
    LAPILLI_CHECK(first.at("resync").get<bool>());
    auto waiting = std::async(std::launch::async, [&] { return w.read(World::after(first)); });
    LAPILLI_CHECK(waiting.wait_for(50ms) == std::future_status::timeout);
    {
        const std::lock_guard lock(w.mutex);
        w.mark.records = "2";
    }
    LAPILLI_CHECK(waiting.wait_for(10s) == std::future_status::ready);
    const Record changed = waiting.get();
    LAPILLI_CHECK(changed.at("position").get<int>() > first.at("position").get<int>());
    LAPILLI_CHECK(!changed.at("resync").get<bool>());

    World quiet;
    const Record place = quiet.read(kWait);
    LAPILLI_CHECK(quiet.read(World::after(place)).at("position") == place.at("position"));
}

LAPILLI_TEST("nothing comes from another machine, through another name, from another page, or by another method") {
    World w;
    for (const char* path : {kWait, kList}) {
        LAPILLI_CHECK_EQ(w.ask(path, {}, "GET", "100.64.0.7").status, 403);
        LAPILLI_CHECK_EQ(w.ask(path, {{"Origin", "https://example.com"}}).status, 503); // asks for the token, and none is configured
        LAPILLI_CHECK_EQ(w.ask(path, {{"Sec-Fetch-Site", "cross-site"}}).status, 503);
        server::HttpRequest named{.method = "GET", .url = path, .raw_headers = {{"Host", "revisor.example.com"}}, .body = {}, .remote_address = "127.0.0.1"};
        LAPILLI_CHECK_EQ(w.router.handle(named).status, 503);
        for (const char* method : {"POST", "PUT", "PATCH", "DELETE"}) LAPILLI_CHECK_EQ(w.ask(path, {}, method).status, 503);
    }
    LAPILLI_CHECK_EQ(w.services.calls.load(), 0);
}

LAPILLI_TEST("what does not fit is refused, and a failure keeps its text in the log") {
    World w;
    for (const char* query : {"?epoch=e", "?position=1", "?epoch=e&position=0", "?epoch=e&position=-1", "?epoch=e&position=1x", "?epoch=e&position=99999999999999999999",
                              "?epoch=&position=1", "?since=1", "?epoch=e&epoch=e&position=1"}) {
        const auto answer = w.ask(std::string(kWait) + query);
        LAPILLI_CHECK_EQ(answer.status, 400);
        LAPILLI_CHECK_EQ(Record::parse(answer.body).at("code").get<std::string>(), std::string("REVISOR_INVALID_ARGUMENT"));
    }
    for (const char* query : {"?limit=0", "?limit=201", "?limit=", "?state=none", "?view=all", "?cursor=x", "?updatedAfter=today", "?include=reviewReport"}) {
        LAPILLI_CHECK_EQ(w.ask(std::string(kList) + query).status, 400);
    }
    w.broken = true;
    const auto failed = w.ask(kList);
    LAPILLI_CHECK_EQ(failed.status, 500);
    LAPILLI_CHECK(failed.body.find("secret") == std::string::npos);
    LAPILLI_CHECK_EQ(w.logs.size(), std::size_t{1});
}

LAPILLI_TEST("only a few wait at once, and closing ends them all") {
    World w(60s);
    const std::string path = World::after(w.read(kWait));
    std::vector<std::future<int>> waiting;
    for (std::size_t i = 0; i < wire::kStateWaits; ++i) waiting.push_back(std::async(std::launch::async, [&] { return w.ask(path).status; }));
    std::this_thread::sleep_for(200ms);
    const auto more = w.ask(path);
    LAPILLI_CHECK_EQ(more.status, 503);
    LAPILLI_CHECK_EQ(Record::parse(more.body).at("code").get<std::string>(), std::string("REVISOR_BUSY"));
    LAPILLI_CHECK_EQ(w.ask(kList).status, 200);
    w.state.close();
    for (auto& each : waiting) {
        LAPILLI_CHECK(each.wait_for(10s) == std::future_status::ready);
        LAPILLI_CHECK_EQ(each.get(), 503);
    }
}
