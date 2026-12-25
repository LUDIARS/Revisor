// Domain: review-queue-scheduling
// The worker's scheduling (stage 5d): the cases of test/queue-read-backoff.test.mjs,
// test/review-job-scheduler.test.mjs, test/worker-pool.test.mjs, test/review-stage-workers.test.mjs and
// test/worker-command.test.mjs, on threads instead of promises.
#include "common/js_value.hpp"
#include "common/numbers.hpp"
#include "worker/review_scheduler.hpp"
#include "worker/review_worker.hpp"
#include "worker/stage_child.hpp"

#include "lapilli/process.hpp"
#include "lapilli/test/check.hpp"

#include <atomic>
#include <chrono>
#include <concepts>
#include <optional>
#include <future>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using namespace revisor::worker;
using lapilli::Json;
using namespace std::chrono_literals;

namespace {

/** Waits until `predicate` holds (fails the test after five seconds). */
template <std::predicate Predicate>
bool wait_until(Predicate predicate) {
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (!predicate()) {
        if (std::chrono::steady_clock::now() > deadline) return false;
        std::this_thread::sleep_for(1ms);
    }
    return true;
}

/** A queue of plain jobs shared between the test and the drain. */
struct FakeQueue {
    std::mutex mutex;
    std::vector<Json> entries;
    std::atomic<int> claims{0};

    void push(const std::string& id, const std::string& lane) {
        std::lock_guard<std::mutex> guard(mutex);
        Json job = Json::object();
        job["id"] = id;
        job["status"] = "queued";
        job["reviewLane"] = lane;
        entries.push_back(job);
    }
    std::size_t size() {
        std::lock_guard<std::mutex> guard(mutex);
        return entries.size();
    }
    DrainJobs jobs() {
        DrainJobs out;
        out.state = [this] {
            std::lock_guard<std::mutex> guard(mutex);
            Json state = Json::object();
            state["jobs"] = Json::array();
            for (const Json& job : entries) state["jobs"].push_back(job);
            state["queued"] = revisor::js::narrow<int>(entries.size());
            return state;
        };
        out.claim_next = [this](const std::string& lane) {
            std::lock_guard<std::mutex> guard(mutex);
            claims += 1;
            for (auto it = entries.begin(); it != entries.end(); ++it) {
                if ((*it)["reviewLane"] == lane) {
                    Json job = *it;
                    entries.erase(it);
                    return job;
                }
            }
            return Json();
        };
        return out;
    }
};

/** A gate a fake run waits on. */
struct Gate {
    std::mutex mutex;
    std::condition_variable cv;
    bool open = false;
    void release() {
        std::lock_guard<std::mutex> guard(mutex);
        open = true;
        cv.notify_all();
    }
    void wait() {
        std::unique_lock<std::mutex> lock(mutex);
        cv.wait(lock, [&] { return open; });
    }
};

std::string message_of(const std::function<void()>& run) {
    try {
        run();
    } catch (const std::exception& error) {
        return error.what();
    }
    return "";
}

} // namespace

// ---- queue-read-backoff ----

LAPILLI_TEST("queue read backoff doubles up to the cap and gives up after the count") {
    QueueReadBackoff backoff;
    std::vector<long long> delays;
    QueueReadFailureRecord last;
    for (int i = 0; i < 20; ++i) {
        last = backoff.record_failure(1000 + i);
        delays.push_back(last.delay_ms);
    }
    LAPILLI_CHECK_EQ(delays[0], 250LL);
    LAPILLI_CHECK_EQ(delays[1], 500LL);
    LAPILLI_CHECK_EQ(delays[7], 30000LL);
    LAPILLI_CHECK_EQ(delays[19], 30000LL);
    LAPILLI_CHECK(last.exhausted);
    LAPILLI_CHECK_EQ(last.elapsed_ms, 19LL);
    const auto recovered = backoff.record_success(5000);
    LAPILLI_CHECK(recovered.has_value());
    LAPILLI_CHECK_EQ(recovered->consecutive_failures, 20);
    LAPILLI_CHECK_EQ(recovered->elapsed_ms, 4000LL);
    LAPILLI_CHECK(!backoff.record_success(6000).has_value());
}

LAPILLI_TEST("queue read backoff gives up by elapsed time and checks its policy") {
    QueueReadBackoff backoff;
    LAPILLI_CHECK(!backoff.record_failure(0).exhausted);
    LAPILLI_CHECK(backoff.record_failure(10 * 60'000).exhausted);
    QueueReadPolicy bad;
    bad.multiplier = 0.5;
    LAPILLI_CHECK_EQ(message_of([&] { QueueReadBackoff b(bad); }),
                     std::string("Queue read policy multiplier must be at least 1."));
    QueueReadPolicy shorter;
    shorter.max_delay_ms = 100;
    LAPILLI_CHECK_EQ(message_of([&] { QueueReadBackoff b(shorter); }),
                     std::string("Queue read policy maxDelayMs must not be shorter than initialDelayMs."));
    QueueReadPolicy zero;
    zero.initial_delay_ms = 0;
    LAPILLI_CHECK_EQ(message_of([&] { QueueReadBackoff b(zero); }),
                     std::string("Queue read policy initialDelayMs must be a positive number."));
}

// ---- review-job-scheduler ----

LAPILLI_TEST("rejects a reservation larger than two slots") {
    FakeQueue queue;
    DrainOptions options;
    options.jobs = queue.jobs();
    options.concurrency = 4;
    options.reservation = 3;
    options.run = [](const Json&) {};
    LAPILLI_CHECK(message_of([&] { drain_review_jobs(options); }).find("1 or 2") != std::string::npos);
}

LAPILLI_TEST("holds persisted fast jobs when no fast-lane slot is configured") {
    FakeQueue queue;
    queue.push("fast-legacy", "fast");
    DrainOptions options;
    options.jobs = queue.jobs();
    options.concurrency = 1;
    options.reservation = 0;
    options.run = [](const Json&) {};
    const DrainOutcome outcome = drain_review_jobs(options);
    LAPILLI_CHECK_EQ(outcome.ran, 0);
    LAPILLI_CHECK_EQ(outcome.held_fast, 1);
    LAPILLI_CHECK_EQ(queue.claims.load(), 0);
}

LAPILLI_TEST("a fast job arriving during standard work enters the reserved slot") {
    FakeQueue queue;
    queue.push("standard-1", "standard");
    Gate normal;
    Gate fast;
    std::mutex started_mutex;
    std::vector<std::string> started;
    DrainOptions options;
    options.jobs = queue.jobs();
    options.concurrency = 2;
    options.reservation = 1;
    options.queue_check_interval = 1ms;
    options.run = [&](const Json& job) {
        {
            std::lock_guard<std::mutex> guard(started_mutex);
            started.push_back(job["id"].get<std::string>());
        }
        (job["reviewLane"] == "fast" ? fast : normal).wait();
    };
    auto draining = std::async(std::launch::async, [&] { return drain_review_jobs(options); });
    LAPILLI_CHECK(wait_until([&] {
        std::lock_guard<std::mutex> guard(started_mutex);
        return started.size() == 1;
    }));
    queue.push("fast-1", "fast");
    LAPILLI_CHECK(wait_until([&] {
        std::lock_guard<std::mutex> guard(started_mutex);
        return started.size() == 2;
    }));
    LAPILLI_CHECK_EQ(started[0], std::string("standard-1"));
    LAPILLI_CHECK_EQ(started[1], std::string("fast-1"));
    fast.release();
    normal.release();
    const DrainOutcome outcome = draining.get();
    LAPILLI_CHECK_EQ(outcome.ran, 2);
    LAPILLI_CHECK_EQ(outcome.held_fast, 0);
}

LAPILLI_TEST("never runs more reviews at once than the configured concurrency") {
    FakeQueue queue;
    queue.push("fast-1", "fast");
    for (const char* id : {"job-1", "job-2", "job-3"}) queue.push(id, "standard");
    std::atomic<int> running{0};
    std::atomic<int> maximum{0};
    std::atomic<int> entered{0};
    Gate first;
    Gate second;
    DrainOptions options;
    options.jobs = queue.jobs();
    options.concurrency = 3;
    options.reservation = 1;
    options.queue_check_interval = 1ms;
    options.run = [&](const Json&) {
        const int now = ++running;
        int seen = maximum.load();
        while (now > seen && !maximum.compare_exchange_weak(seen, now)) {
        }
        const int order = ++entered;
        (order <= 3 ? first : second).wait();
        --running;
    };
    auto draining = std::async(std::launch::async, [&] { return drain_review_jobs(options); });
    LAPILLI_CHECK(wait_until([&] { return entered.load() == 3; }));
    std::this_thread::sleep_for(20ms);
    LAPILLI_CHECK_EQ(maximum.load(), 3);
    LAPILLI_CHECK_EQ(queue.size(), std::size_t{1});
    first.release();
    LAPILLI_CHECK(wait_until([&] { return entered.load() == 4; }));
    second.release();
    LAPILLI_CHECK_EQ(draining.get().ran, 4);
    LAPILLI_CHECK_EQ(maximum.load(), 3);
}

LAPILLI_TEST("a failing queue check backs off and keeps the running review alive") {
    FakeQueue queue;
    queue.push("job-1", "standard");
    queue.push("job-2", "standard");
    DrainJobs jobs = queue.jobs();
    std::atomic<int> failures_left{0};
    const auto real_state = jobs.state;
    jobs.state = [&]() -> Json {
        if (failures_left > 0) {
            --failures_left;
            throw revisor::js::ThrownError("Error", "out of memory while reading PR-BODY-MUST-NOT-BE-LOGGED");
        }
        return real_state();
    };
    std::mutex log_mutex;
    std::vector<std::pair<std::string, Json>> events;
    std::vector<long long> slept;
    Gate first;
    std::atomic<int> started{0};
    DrainOptions options;
    options.jobs = jobs;
    options.concurrency = 1;
    options.queue_check_interval = 1ms;
    options.log_event = [&](const std::string& event, const Json& detail, const std::string&) {
        std::lock_guard<std::mutex> guard(log_mutex);
        events.emplace_back(event, detail);
    };
    options.sleep = [&](std::chrono::milliseconds delay) {
        std::lock_guard<std::mutex> guard(log_mutex);
        slept.push_back(delay.count());
    };
    options.run = [&](const Json& job) {
        ++started;
        if (job["id"] == "job-1") first.wait();
    };
    auto draining = std::async(std::launch::async, [&] { return drain_review_jobs(options); });
    LAPILLI_CHECK(wait_until([&] { return started.load() == 1; }));
    failures_left = 3;
    LAPILLI_CHECK(wait_until([&] { return failures_left.load() == 0; }));
    first.release();
    const DrainOutcome outcome = draining.get();
    LAPILLI_CHECK_EQ(outcome.ran, 2);
    std::lock_guard<std::mutex> guard(log_mutex);
    LAPILLI_CHECK_EQ(slept.size(), std::size_t{3});
    LAPILLI_CHECK_EQ(slept[0], 250LL);
    LAPILLI_CHECK_EQ(slept[2], 1000LL);
    LAPILLI_CHECK_EQ(events.size(), std::size_t{4});
    LAPILLI_CHECK_EQ(events[0].first, std::string("review_queue_read_failed"));
    LAPILLI_CHECK_EQ(events[0].second["operation"], Json("state"));
    LAPILLI_CHECK_EQ(events[0].second["activeReviews"], Json(1));
    LAPILLI_CHECK(events[0].second.dump().find("PR-BODY") == std::string::npos);
    LAPILLI_CHECK_EQ(events[3].first, std::string("review_queue_read_recovered"));
    LAPILLI_CHECK_EQ(events[3].second["consecutiveFailures"], Json(3));
}

LAPILLI_TEST("giving up waits for running reviews to finish before rejecting") {
    FakeQueue queue;
    queue.push("job-1", "standard");
    DrainJobs jobs = queue.jobs();
    std::atomic<bool> failing{false};
    const auto real_state = jobs.state;
    jobs.state = [&]() -> Json {
        if (failing) throw std::runtime_error("busy");
        return real_state();
    };
    Gate gate;
    std::atomic<bool> started{false};
    std::atomic<bool> finished{false};
    DrainOptions options;
    options.jobs = jobs;
    options.concurrency = 1;
    options.queue_check_interval = 1ms;
    options.queue_read_policy.max_consecutive_failures = 2;
    options.sleep = [](std::chrono::milliseconds) {};
    options.run = [&](const Json&) {
        started = true;
        gate.wait();
        std::this_thread::sleep_for(20ms);
        finished = true;
    };
    auto draining = std::async(std::launch::async, [&] {
        try {
            drain_review_jobs(options);
        } catch (const QueueReadUnavailableError& error) {
            return std::string(finished.load() ? "after:" : "before:") + error.what();
        }
        return std::string("no error");
    });
    LAPILLI_CHECK(wait_until([&] { return started.load(); }));
    failing = true;
    std::this_thread::sleep_for(20ms);
    gate.release();
    // The elapsed milliseconds come from the real clock, so only the prefix is fixed.
    const std::string outcome = draining.get();
    LAPILLI_CHECK(outcome.rfind("after:Review queue state kept failing: 2 consecutive failure(s) over ", 0) == 0);
    LAPILLI_CHECK(outcome.size() > 3 && outcome.compare(outcome.size() - 4, 4, " ms.") == 0);
}

LAPILLI_TEST("one failing review does not abort the other running reviews") {
    FakeQueue queue;
    queue.push("job-1", "standard");
    queue.push("job-2", "standard");
    std::atomic<bool> second_done{false};
    Gate gate;
    DrainOptions options;
    options.jobs = queue.jobs();
    options.concurrency = 3;
    options.reservation = 1;
    options.queue_check_interval = 1ms;
    options.run = [&](const Json& job) {
        if (job["id"] == "job-1") throw std::runtime_error("boom");
        gate.wait();
        second_done = true;
    };
    auto draining = std::async(std::launch::async, [&] { return message_of([&] { drain_review_jobs(options); }); });
    std::this_thread::sleep_for(20ms);
    gate.release();
    LAPILLI_CHECK_EQ(draining.get(), std::string("boom"));
    LAPILLI_CHECK(second_done.load());
}

// ---- auxiliary-model-selection ----

LAPILLI_TEST("the auxiliary reviewer is the one with the fewest active review calls") {
    LAPILLI_CHECK_EQ(select_auxiliary_reviewer({}), std::string("codex-sol"));
    Json request = Json::parse(R"({"stage":"reviewer","options":{"reviewer":"codex-sol"}})");
    LAPILLI_CHECK_EQ(select_auxiliary_reviewer({request}), std::string("claude-opus"));
    Json forced = Json::parse(R"({"stage":"reviewer","options":{"reviewer":"codex-sol","forcedModel":"opus"}})");
    LAPILLI_CHECK_EQ(select_auxiliary_reviewer({forced}), std::string("codex-sol"));
}

// ---- worker-pool ----

namespace {

/** A launcher whose tasks wait until the test answers them. */
struct ScriptedLauncher {
    std::mutex mutex;
    std::condition_variable cv;
    std::vector<std::string> started;
    std::map<std::string, std::pair<bool, Json>> answers; // number → (ok, value)

    StageLauncher launcher() {
        return [this](const Json& request, const ProgressCall& on_progress, const std::atomic<bool>& cancel,
                      const std::string& slot) -> Json {
            const std::string key = std::to_string(request.value("number", 0));
            {
                std::lock_guard<std::mutex> guard(mutex);
                started.push_back(key + "@" + slot);
            }
            on_progress(Json::parse(R"({"type":"stage-start"})"));
            std::unique_lock<std::mutex> lock(mutex);
            // The pool's cancel flag is polled, as the child launcher's watcher does.
            while (answers.count(key) == 0 && !cancel.load()) cv.wait_for(lock, 2ms);
            if (cancel.load() && answers.count(key) == 0) throw StageWorkerExited("SIGTERM");
            const auto answer = answers[key];
            if (!answer.first) {
                if (answer.second == "exit") throw StageWorkerExited("1");
                throw std::runtime_error(answer.second.get<std::string>());
            }
            return answer.second;
        };
    }
    void answer(int number, bool ok, const Json& value) {
        std::lock_guard<std::mutex> guard(mutex);
        answers[std::to_string(number)] = {ok, value};
        cv.notify_all();
    }
    std::vector<std::string> starts() {
        std::lock_guard<std::mutex> guard(mutex);
        return started;
    }
};

Json stage_request(const char* stage, int number) {
    Json request = Json::object();
    request["stage"] = stage;
    request["repository"] = "example/repo";
    request["number"] = number;
    request["localPrId"] = "pr-" + std::to_string(number);
    request["options"] = Json::object();
    return request;
}

} // namespace

LAPILLI_TEST("delivers progress before the result and keeps the worker ids") {
    ScriptedLauncher script;
    StagePoolOptions options;
    options.size = 1;
    options.launch = script.launcher();
    int counter = 0;
    options.create_id = [&] { return "task-" + std::to_string(++counter); };
    StagePool pool(std::move(options));
    std::vector<std::string> seen;
    StageRunOptions run;
    run.on_progress = [&](const Json& progress) { seen.push_back(progress["type"].get<std::string>()); };
    auto result = std::async(std::launch::async, [&] { return pool.run(stage_request("reviewer", 7), run); });
    LAPILLI_CHECK(wait_until([&] { return script.starts().size() == 1; }));
    const Json state = pool.state();
    LAPILLI_CHECK_EQ(state["workers"]["running"], Json(1));
    LAPILLI_CHECK_EQ(state["running"][0]["workerId"], Json("worker-1"));
    LAPILLI_CHECK_EQ(state["running"][0]["stage"], Json("reviewer"));
    LAPILLI_CHECK_EQ(state["running"][0]["number"], Json(7));
    script.answer(7, true, Json(7));
    LAPILLI_CHECK_EQ(result.get(), Json(7));
    LAPILLI_CHECK_EQ(seen.size(), std::size_t{1});
    LAPILLI_CHECK_EQ(pool.state()["workers"]["idle"], Json(1));
}

LAPILLI_TEST("runs one standard task at a time while a slot stays reserved for the fast lane") {
    ScriptedLauncher script;
    StagePoolOptions options;
    options.size = 2;
    options.launch = script.launcher();
    StagePool pool(std::move(options));
    LAPILLI_CHECK_EQ(pool.fast_lane_reservation(), 1);
    StageRunOptions standard;
    auto first = std::async(std::launch::async, [&] { return pool.run(stage_request("reviewer", 1), standard); });
    LAPILLI_CHECK(wait_until([&] { return script.starts().size() == 1; }));
    auto second = std::async(std::launch::async, [&] { return pool.run(stage_request("reviewer", 2), standard); });
    LAPILLI_CHECK(wait_until([&] { return pool.state()["queued"].size() == 1; }));
    std::this_thread::sleep_for(10ms);
    LAPILLI_CHECK_EQ(script.starts().size(), std::size_t{1});
    StageRunOptions fast;
    fast.review_lane = "fast";
    auto third = std::async(std::launch::async, [&] { return pool.run(stage_request("reviewer", 3), fast); });
    LAPILLI_CHECK(wait_until([&] { return script.starts().size() == 2; }));
    LAPILLI_CHECK_EQ(script.starts()[1].substr(0, 2), std::string("3@"));
    script.answer(1, true, Json(1));
    script.answer(3, true, Json(3));
    LAPILLI_CHECK_EQ(first.get(), Json(1));
    LAPILLI_CHECK_EQ(third.get(), Json(3));
    script.answer(2, true, Json(2));
    LAPILLI_CHECK_EQ(second.get(), Json(2));
}

LAPILLI_TEST("a ready review goes before diagnostics that were queued first") {
    ScriptedLauncher script;
    StagePoolOptions options;
    options.size = 1;
    options.launch = script.launcher();
    StagePool pool(std::move(options));
    StageRunOptions low;
    auto blocker = std::async(std::launch::async, [&] { return pool.run(stage_request("reviewer", 1), low); });
    LAPILLI_CHECK(wait_until([&] { return script.starts().size() == 1; }));
    auto diagnostics = std::async(std::launch::async, [&] { return pool.run(stage_request("reviewer", 2), low); });
    LAPILLI_CHECK(wait_until([&] { return pool.state()["queued"].size() == 1; }));
    StageRunOptions urgent;
    urgent.priority = 0;
    auto review = std::async(std::launch::async, [&] { return pool.run(stage_request("reviewer", 3), urgent); });
    LAPILLI_CHECK(wait_until([&] { return pool.state()["queued"].size() == 2; }));
    LAPILLI_CHECK_EQ(pool.state()["queued"][0]["number"], Json(3));
    script.answer(1, true, Json(1));
    LAPILLI_CHECK(wait_until([&] { return script.starts().size() == 2; }));
    LAPILLI_CHECK_EQ(script.starts()[1].substr(0, 2), std::string("3@"));
    script.answer(3, true, Json(3));
    script.answer(2, true, Json(2));
    blocker.get();
    review.get();
    diagnostics.get();
}

LAPILLI_TEST("a task error is rejected and a dead worker is replaced under a new id") {
    ScriptedLauncher script;
    StagePoolOptions options;
    options.size = 1;
    options.launch = script.launcher();
    std::mutex log_mutex;
    std::vector<std::string> events;
    options.log = [&](const std::string& event, const Json&, const std::string&) {
        std::lock_guard<std::mutex> guard(log_mutex);
        events.push_back(event);
    };
    StagePool pool(std::move(options));
    StageRunOptions run;
    script.answer(1, false, Json("stage failed"));
    LAPILLI_CHECK_EQ(message_of([&] { pool.run(stage_request("reviewer", 1), run); }), std::string("stage failed"));
    script.answer(2, false, Json("exit"));
    LAPILLI_CHECK_EQ(message_of([&] { pool.run(stage_request("reviewer", 2), run); }),
                     std::string("PR review worker exited (1)."));
    script.answer(3, true, Json(3));
    LAPILLI_CHECK_EQ(pool.run(stage_request("reviewer", 3), run), Json(3));
    LAPILLI_CHECK_EQ(script.starts()[2], std::string("3@worker-2"));
    std::lock_guard<std::mutex> guard(log_mutex);
    LAPILLI_CHECK_EQ(events.back(), std::string("review_worker_spawned"));
}

LAPILLI_TEST("an auxiliary review gets the reviewer with the fewest active calls") {
    ScriptedLauncher script;
    std::mutex seen_mutex;
    std::vector<Json> seen;
    StagePoolOptions options;
    options.size = 3;
    options.fast_lane_slots = 1;
    const StageLauncher inner = script.launcher();
    options.launch = [&](const Json& request, const ProgressCall& progress, const std::atomic<bool>& cancel,
                         const std::string& slot) {
        {
            std::lock_guard<std::mutex> guard(seen_mutex);
            seen.push_back(request);
        }
        return inner(request, progress, cancel, slot);
    };
    StagePool pool(std::move(options));
    StageRunOptions run;
    Json main = stage_request("reviewer", 1);
    main["options"]["reviewer"] = "codex-sol";
    auto first = std::async(std::launch::async, [&] { return pool.run(main, run); });
    LAPILLI_CHECK(wait_until([&] { return script.starts().size() == 1; }));
    Json auxiliary = stage_request("reviewer", 2);
    auxiliary["options"]["purpose"] = "auxiliary";
    auxiliary["options"]["forcedModel"] = "codex";
    auto second = std::async(std::launch::async, [&] { return pool.run(auxiliary, run); });
    LAPILLI_CHECK(wait_until([&] { return script.starts().size() == 2; }));
    {
        std::lock_guard<std::mutex> guard(seen_mutex);
        LAPILLI_CHECK_EQ(seen[1]["options"]["reviewer"], Json("claude-opus"));
        LAPILLI_CHECK_EQ(seen[1]["options"]["forcedModel"], Json(""));
        LAPILLI_CHECK_EQ(seen[1]["options"]["forcedEffort"], Json(""));
    }
    script.answer(1, true, Json(1));
    script.answer(2, true, Json(2));
    first.get();
    second.get();
}

LAPILLI_TEST("closing rejects queued and running tasks") {
    ScriptedLauncher script;
    StagePoolOptions options;
    options.size = 1;
    options.launch = script.launcher();
    StagePool pool(std::move(options));
    StageRunOptions run;
    auto running = std::async(std::launch::async, [&] { return message_of([&] { pool.run(stage_request("reviewer", 1), run); }); });
    LAPILLI_CHECK(wait_until([&] { return script.starts().size() == 1; }));
    auto queued = std::async(std::launch::async, [&] { return message_of([&] { pool.run(stage_request("reviewer", 2), run); }); });
    LAPILLI_CHECK(wait_until([&] { return pool.state()["queued"].size() == 1; }));
    pool.close();
    LAPILLI_CHECK_EQ(running.get(), std::string("PR review worker pool closed."));
    LAPILLI_CHECK_EQ(queued.get(), std::string("PR review worker pool closed."));
    LAPILLI_CHECK_EQ(message_of([&] { pool.run(stage_request("reviewer", 3), run); }),
                     std::string("PR review worker pool is closing."));
    LAPILLI_CHECK_EQ(pool.state()["workers"]["idle"], Json(0));
}

// ---- review-stage-workers ----

LAPILLI_TEST("each review concern has its own pool and an unknown stage is refused") {
    std::mutex mutex;
    std::vector<std::string> routed;
    ReviewStageWorkersOptions options;
    options.size = 1;
    options.launcher_for = [&](const std::string& queue) -> StageLauncher {
        return [&, queue](const Json& request, const ProgressCall&, const std::atomic<bool>&, const std::string&) {
            std::lock_guard<std::mutex> guard(mutex);
            routed.push_back(queue + ":" + request["stage"].get<std::string>());
            return Json(queue);
        };
    };
    // A pool's worker thread can still be notifying after run() has returned.
    std::atomic<int> notified{0};
    options.on_state_change = [&](const Json&) { ++notified; };
    ReviewStageWorkers workers(std::move(options));
    StageRunOptions run;
    LAPILLI_CHECK_EQ(workers.run(stage_request("anatomia", 1), run), Json("anatomia"));
    LAPILLI_CHECK_EQ(workers.run(stage_request("anatomia_initial", 1), run), Json("anatomia"));
    LAPILLI_CHECK_EQ(workers.run(stage_request("registered_tests", 1), run), Json("tests"));
    LAPILLI_CHECK_EQ(workers.run(stage_request("reviewer", 1), run), Json("review"));
    LAPILLI_CHECK_EQ(workers.run(stage_request("security", 1), run), Json("security"));
    LAPILLI_CHECK_EQ(message_of([&] { workers.run(stage_request("deploy", 1), run); }),
                     std::string("Unsupported review work stage 'deploy'."));
    const Json state = workers.state();
    LAPILLI_CHECK_EQ(state["queues"].size(), std::size_t{4});
    LAPILLI_CHECK_EQ(state["queues"][1]["label"], Json("登録テスト"));
    LAPILLI_CHECK_EQ(state["queues"][0]["workers"]["configured"], Json(1));
    LAPILLI_CHECK(notified.load() > 0);
    workers.close();
}

// ---- the review-stage child ----

LAPILLI_TEST("the stage child reports progress and the stage's error") {
    const std::optional<std::string> binary_value =
        lapilli::process::env_get(lapilli::process::current_environment(), "REVISOR_NATIVE_BIN");
    if (!binary_value || binary_value->empty()) return;
    const std::string binary = *binary_value;
    ChildStageOptions options;
    options.executable = binary;
    const StageLauncher launch = child_stage_launcher(options);
    std::vector<Json> progress;
    std::atomic<bool> cancel{false};
    Json request = stage_request("deploy", 4);
    const std::string message = message_of([&] {
        launch(request, [&](const Json& record) { progress.push_back(record); }, cancel, "worker-1");
    });
    LAPILLI_CHECK_EQ(message, std::string("Unsupported review work stage 'deploy'."));
    LAPILLI_CHECK_EQ(progress.size(), std::size_t{1});
    LAPILLI_CHECK_EQ(progress[0]["type"], Json("stage-start"));
    LAPILLI_CHECK(progress[0]["at"].is_string());
    Json bad = Json::object();
    bad["stage"] = "reviewer";
    const std::string invalid = message_of([&] { launch(bad, [](const Json&) {}, cancel, "worker-1"); });
    LAPILLI_CHECK_EQ(invalid, std::string("Review work options must be an object."));
}

// ---- worker-command ----

namespace {

struct FakeWorkerWorld {
    std::mutex mutex;
    std::map<std::string, Json> pull_requests;
    std::vector<std::string> calls;
    FakeQueue queue;

    ReporterStore store() {
        ReporterStore out;
        out.get_pull_request = [this](const Json& id) {
            std::lock_guard<std::mutex> guard(mutex);
            const auto found = pull_requests.find(id.get<std::string>());
            return found == pull_requests.end() ? Json() : found->second;
        };
        out.update_pull_request = [this](const Json& id, const Json& patch) {
            std::lock_guard<std::mutex> guard(mutex);
            Json& record = pull_requests[id.get<std::string>()];
            for (auto it = patch.begin(); it != patch.end(); ++it) record[it.key()] = it.value();
        };
        out.update_pull_request_with = [this](const Json& id, const std::function<Json(const Json&)>& create) {
            std::lock_guard<std::mutex> guard(mutex);
            Json& record = pull_requests[id.get<std::string>()];
            const Json patch = create(record);
            for (auto it = patch.begin(); it != patch.end(); ++it) record[it.key()] = it.value();
            return record;
        };
        return out;
    }
};

Json queued_job(const std::string& id, const std::string& local_pr_id) {
    Json job = Json::object();
    job["id"] = id;
    job["status"] = "queued";
    job["reviewLane"] = "standard";
    Json request = Json::object();
    request["localPrId"] = local_pr_id;
    request["jobId"] = id;
    request["headSha"] = std::string(40, 'a');
    request["repository"] = "example/repo";
    job["request"] = request;
    return job;
}

} // namespace

LAPILLI_TEST("a second worker does nothing while another holds the presence lock") {
    FakeWorkerWorld world;
    ReporterOptions reporter_options;
    LocalPrReporter reporter(world.store(), reporter_options);
    ReviewWorkerDeps deps;
    deps.reporter = &reporter;
    bool ready = false;
    deps.signal_ready = [&] { ready = true; };
    deps.acquire_presence = [] { return std::function<void()>(); };
    const ReviewWorkerOutcome outcome = run_review_worker(deps);
    LAPILLI_CHECK(outcome.skipped);
    LAPILLI_CHECK(ready);
}

LAPILLI_TEST("the worker drains the queue, settles each job and releases its presence") {
    FakeWorkerWorld world;
    world.pull_requests["pr-1"] = Json::parse(R"({"id":"pr-1","repository":"example/repo","jobId":"job-1","status":"queued"})");
    world.pull_requests["pr-2"] = Json::parse(R"({"id":"pr-2","repository":"example/repo","jobId":"job-2","status":"queued"})");
    {
        std::lock_guard<std::mutex> guard(world.queue.mutex);
        world.queue.entries.push_back(queued_job("job-1", "pr-1"));
        world.queue.entries.push_back(queued_job("job-2", "pr-2"));
    }
    ReporterOptions reporter_options;
    LocalPrReporter reporter(world.store(), reporter_options);
    ReviewWorkerDeps deps;
    deps.reporter = &reporter;
    const DrainJobs drain = world.queue.jobs();
    std::mutex settle_mutex;
    std::vector<std::string> settled;
    deps.jobs.claim_next = drain.claim_next;
    deps.jobs.state = drain.state;
    deps.jobs.settle = [&](const Json& id, const std::string& status, const Json& error) {
        std::lock_guard<std::mutex> guard(settle_mutex);
        settled.push_back(id.get<std::string>() + ":" + status + (error.is_string() ? ":" + error.get<std::string>() : ""));
    };
    deps.jobs.reclaim_abandoned = [] { return Json::parse(R"({"requeued":[],"exhausted":[]})"); };
    deps.run_pr = [](const RunnerDeps& runner, const Json& request) -> Json {
        if (request["localPrId"] == "pr-2") throw std::runtime_error("review failed");
        // A stage goes through the pools, which hand it to the launcher.
        Json work = stage_request("reviewer", 1);
        return runner.schedule_work(work, Json::parse(R"({"priority":0})"), [](const Json&) {});
    };
    deps.launcher_for = [](const std::string&) -> StageLauncher {
        return [](const Json&, const ProgressCall&, const std::atomic<bool>&, const std::string&) {
            return Json::parse(R"({"decision":"pass"})");
        };
    };
    int acquired = 0;
    int released = 0;
    deps.acquire_presence = [&] {
        ++acquired;
        return std::function<void()>([&] { ++released; });
    };
    std::vector<Json> states;
    deps.write_state = [&](const Json& state) { states.push_back(state); };
    bool cleared = false;
    deps.clear_state = [&] { cleared = true; };
    std::vector<std::string> lines;
    deps.log = [&](const std::string& line) { lines.push_back(line); };
    deps.recover_interrupted_reviews = [] { return Json::parse(R"({"recovered":[],"failed":[]})"); };
    deps.worker_count = 2;
    deps.queue_check_interval = 1ms;
    const ReviewWorkerOutcome outcome = run_review_worker(deps);
    LAPILLI_CHECK_EQ(outcome.ran, 2);
    LAPILLI_CHECK(!outcome.skipped);
    LAPILLI_CHECK_EQ(acquired, 1);
    LAPILLI_CHECK_EQ(released, 1);
    LAPILLI_CHECK(cleared);
    LAPILLI_CHECK(!states.empty());
    LAPILLI_CHECK_EQ(states.front()["queues"].size(), std::size_t{4});
    std::sort(settled.begin(), settled.end());
    LAPILLI_CHECK_EQ(settled.size(), std::size_t{2});
    LAPILLI_CHECK_EQ(settled[0], std::string("job-1:completed"));
    LAPILLI_CHECK_EQ(settled[1], std::string("job-2:failed:review failed"));
    LAPILLI_CHECK_EQ(lines.back(), std::string("Revisor worker recovered interrupted reviews: recovered=0 failed=0"));
}
