// Domain: ui-http-boundary
// What the worker changed reaches the pages: the table between the two processes, and the relay in the server.
#include "server/worker_event_relay.hpp"

#include "cli/file_lock.hpp"

#include "lapilli/fs.hpp"
#include "lapilli/test/check.hpp"

#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <mutex>
#include <string>
#include <vector>

using namespace revisor;
using lapilli::Json;
namespace stdfs = std::filesystem;

namespace {

Json change(const std::string& id, const std::string& check) {
    return {{"type", "pull_request.updated"}, {"pullRequestId", id}, {"checkStatus", check}};
}

struct Bench {
    stdfs::path directory = stdfs::temp_directory_path() / ("revisor-event-relay-test-" + cli::new_random_uuid());
    std::string path = lapilli::fs::to_utf8(directory / "revisor.db");
    ~Bench() {
        std::error_code ignored;
        stdfs::remove_all(directory, ignored);
    }
};

} // namespace

LAPILLI_TEST("the table keeps the order and forgets what is old") {
    Bench bench;
    std::int64_t now = 1000;
    store::EventFeed feed(bench.path, {}, [&] { return now; });
    LAPILLI_CHECK(feed.last() == 0);
    feed.publish(change("a", "queued"));
    now = 2000;
    feed.publish(change("b", "running"));
    const auto all = feed.after(0);
    LAPILLI_CHECK(all.size() == 2 && all[0].event == change("a", "queued") && all[1].seq == feed.last());
    LAPILLI_CHECK(feed.after(all[0].seq).size() == 1 && feed.after(0, 1).size() == 1);
    feed.forget_before(2000);
    LAPILLI_CHECK(feed.after(0).size() == 1 && feed.after(0)[0].event == change("b", "running"));
}

LAPILLI_TEST("of several changes of one PR the last is told") {
    const auto told = server::latest_of_each({{1, change("a", "queued")}, {2, change("b", "queued")}, {3, change("a", "running")},
                                              {4, {{"type", "review_work.updated"}}}, {5, {{"type", "review_work.updated"}}}});
    LAPILLI_CHECK(told == (std::vector<Json>{change("b", "queued"), change("a", "running"), {{"type", "review_work.updated"}}}));
}

LAPILLI_TEST("the relay tells what another connection writes after it began, and nothing older") {
    Bench bench;
    store::EventFeed worker(bench.path);
    worker.publish(change("old", "queued"));
    store::EventFeed feed(bench.path);
    std::mutex mutex;
    std::condition_variable came;
    std::vector<Json> told;
    server::WorkerEventRelay relay(feed, [&](const Json& event) {
        const std::lock_guard lock(mutex);
        told.push_back(event);
        came.notify_all();
    }, [](const std::string&) {});
    // Written again until it is seen: the relay may still be on its way to its first look.
    std::unique_lock lock(mutex);
    for (int i = 0; i < 40 && told.empty(); ++i) {
        lock.unlock();
        worker.publish(change("new", "running"));
        lock.lock();
        came.wait_for(lock, std::chrono::milliseconds(250), [&] { return !told.empty(); });
    }
    LAPILLI_CHECK(!told.empty() && told[0] == change("new", "running"));
}
