// Domain: review-queue-scheduling
#include "worker/review_queue.hpp"

#include "lapilli/test/check.hpp"

#include <cstdint>
#include <stdexcept>
#include <string>

namespace {

using lapilli::Json;
const std::string hash(64, 'a');
const std::string head(40, 'b');
const std::string base(40, 'c');

Json check(std::string id) {
    return Json{{"id", id}, {"version", "v1"}, {"inputs", hash}, {"environment", hash}, {"lane", "long"},
                {"cpu", 1}, {"ramMiB", 64}, {"isolation", "declared"}, {"exclusive", Json::array()},
                {"needs", Json::array()}, {"timeoutMs", 120000}};
}

Json plan(int pr = 1) {
    return Json{{"repository", "test/sample"}, {"pr", pr}, {"generation", 1}, {"policy", hash},
                {"head", head}, {"base", base}, {"ttlMs", 500000}, {"checks", Json::array({check("unit")})}};
}

struct Queue {
    Json pool;
    std::int64_t now = 1;
    explicit Queue(int slots = 2, int budget = 2000000) {
        send({{"op", "init"}, {"capacity", {{"slots", slots}, {"cpu", 2}, {"ramMiB", 128}, {"cpuMs", budget}}}});
    }
    Json send(const Json& e) {
        auto copy = pool;
        auto reply = revisor::worker::review_queue_event(copy, e, now);
        LAPILLI_CHECK(reply.at("formalPass") == false);
        pool = copy;
        return reply.at("result");
    }
    bool refuses(const Json& e) {
        try { send(e); } catch (const std::exception&) { return true; }
        return false;
    }
    Json submit(const Json& p) { return send({{"op", "submit"}, {"plan", p}}); }
    Json claim() { return send({{"op", "claim"}}); }
    Json status(const Json& id) { return send({{"op", "status"}}).at("runs").at(id.get<std::string>()); }
};

Json event(const Json& claim, const char* op) {
    return Json{{"op", op}, {"run", claim.at("run")}, {"id", claim.at("id")}, {"ticket", claim.at("job").at("ticket")}};
}

Json finish(const Json& claim, int code = 0) {
    auto e = event(claim, "finish");
    e.update(Json{{"head", head}, {"base", base}, {"evidence", hash}, {"exit", code}});
    return e;
}

} // namespace

LAPILLI_TEST("missing heartbeat fences old report and holds capacity until stop; bounded retry resumes") {
    Queue q(1);
    auto id = q.submit(plan());
    auto first = q.claim();
    LAPILLI_CHECK(q.refuses(finish(first)));
    q.send(event(first, "ack"));
    auto beat = event(first, "beat");
    beat.update(Json{{"seq", 4}, {"checkpoint", hash}});
    q.now += 29000;
    q.send(beat);
    LAPILLI_CHECK(q.refuses(beat));
    q.now += 30000;
    LAPILLI_CHECK(q.refuses(finish(first)));
    LAPILLI_CHECK(q.claim().is_null());
    q.send(event(first, "stopped"));
    auto second = q.claim();
    LAPILLI_CHECK(second.at("job").at("seq") == 4 && second.at("job").at("checkpoint") == hash);
    q.send(event(second, "ack"));
    LAPILLI_CHECK(q.refuses(finish(first)));
    q.now += 31000;
    q.send(event(second, "stopped"));
    LAPILLI_CHECK(q.status(id).at("state") == "retries-exhausted");
}

LAPILLI_TEST("generation, same-head policy, result identity, cancel and stale replay") {
    Queue q;
    auto p = plan();
    auto id = q.submit(p);
    LAPILLI_CHECK(q.submit(p) == id);
    auto first = q.claim();
    q.send(event(first, "ack"));
    p["policy"] = std::string(64, 'f');
    LAPILLI_CHECK(q.refuses({{"op", "submit"}, {"plan", p}}));
    p["generation"] = 2;
    auto current = q.submit(p);
    LAPILLI_CHECK(current != id && q.status(id).at("state") == "superseded");
    LAPILLI_CHECK(q.refuses(finish(first)));
    q.send(event(first, "stopped"));
    LAPILLI_CHECK(q.refuses({{"op", "submit"}, {"plan", plan()}}));
    auto second = q.claim();
    q.send(event(second, "ack"));
    auto bad = finish(second);
    bad["head"] = base;
    LAPILLI_CHECK(q.refuses(bad));
    q.send({{"op", "cancel"}, {"run", current}});
    LAPILLI_CHECK(q.refuses(finish(second)));
    q.send(event(second, "stopped"));
    LAPILLI_CHECK(q.claim().is_null());
}

LAPILLI_TEST("expiry, timeout, backwards clock, prepaid budget and invalid dependency fail closed") {
    Queue q;
    auto p = plan();
    p["checks"][0]["needs"] = Json::array({"unit"});
    LAPILLI_CHECK(q.refuses({{"op", "submit"}, {"plan", p}}));
    auto id = q.submit(plan());
    auto first = q.claim();
    q.now += 120000;
    LAPILLI_CHECK(q.status(id).at("state") == "timeout");
    q.send(event(first, "stopped"));
    auto other = q.submit(plan(2));
    q.now += 500000;
    LAPILLI_CHECK(q.status(other).at("state") == "expired");
    --q.now;
    LAPILLI_CHECK(q.refuses({{"op", "claim"}}));
    Queue limited(1, 119999);
    auto limited_id = limited.submit(plan());
    LAPILLI_CHECK(limited.claim().at("blocked") == limited_id);
    LAPILLI_CHECK(limited.status(limited_id).at("state") == "budget");
}

LAPILLI_TEST("round robin across reviews, resource exclusion, failure never unlocks dependants") {
    Queue q;
    auto p = plan();
    p["checks"][0]["exclusive"] = Json::array({"db"});
    auto other = p;
    other["pr"] = 2;
    p["checks"].push_back(check("next"));
    auto last = check("integration");
    last["needs"] = Json::array({"unit"});
    p["checks"].push_back(last);
    q.submit(p);
    auto b = q.submit(other);
    auto a = q.claim();
    q.send(event(a, "ack"));
    // The other review waits for "db"; the free slot goes to a check that does not need it.
    auto next = q.claim();
    LAPILLI_CHECK(next.at("run") == a.at("run") && next.at("id") == "next");
    q.send(event(next, "ack"));
    LAPILLI_CHECK(q.claim().is_null());
    LAPILLI_CHECK(q.send(finish(a, 1)) == "failed");
    LAPILLI_CHECK(q.status(next.at("run")).at("jobs").at("next").at("state") == "draining");
    q.send(event(next, "stopped"));
    LAPILLI_CHECK(q.claim().at("run") == b);
    LAPILLI_CHECK(q.claim().is_null());
}

LAPILLI_TEST("unknown isolation runs alone; short then long, capacity shared across lanes") {
    Queue q(4);
    auto p = plan();
    auto fast = check("lint");
    fast["lane"] = "short";
    fast["isolation"] = "unknown";
    p["checks"].push_back(fast);
    p["checks"].push_back(check("third"));
    p["checks"].push_back(check("fourth"));
    q.submit(p);
    auto one = q.claim();
    LAPILLI_CHECK(one.at("id") == "lint" && q.claim().is_null());
    q.send(event(one, "ack"));
    q.send(finish(one));
    LAPILLI_CHECK(q.refuses(finish(one)));
    LAPILLI_CHECK(q.claim().at("id") == "unit");
    LAPILLI_CHECK(q.claim().at("id") == "third");
    LAPILLI_CHECK(q.claim().is_null());
}

LAPILLI_TEST("a resource wait lets others pass, keeps its turn on the resource, and capacity waits still drain") {
    Queue q(4);
    auto db = [](int pr, int cpu) {
        auto p = plan(pr);
        p["checks"][0]["exclusive"] = Json::array({"db"});
        p["checks"][0]["cpu"] = cpu;
        return p;
    };
    q.submit(db(1, 1));
    auto holder = q.claim();
    q.send(event(holder, "ack"));
    auto waiting = q.submit(db(2, 2));
    q.submit(plan(3));
    // Needs two cpus while one is free: drain, nobody passes.
    LAPILLI_CHECK(q.claim().is_null());
    q.send({{"op", "cancel"}, {"run", waiting}});
    waiting = q.submit(db(4, 1));
    auto passed = q.claim();
    LAPILLI_CHECK(passed.at("plan").at("pr") == 3);
    q.send(event(passed, "ack"));
    q.send(finish(holder));
    LAPILLI_CHECK(q.claim().at("run") == waiting);
}
