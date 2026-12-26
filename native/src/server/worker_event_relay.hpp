// Domain: ui-http-boundary
// Passes what the review worker changed (store/event_feed.hpp) on to the open pages.
#pragma once

#include "store/event_feed.hpp"

#include "lapilli/json.hpp"

#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace revisor::server {

/** Of several changes of one PR only the last is told: a page reads the PR again anyway. */
std::vector<lapilli::Json> latest_of_each(std::vector<store::EventFeed::Item> items);

class WorkerEventRelay {
public:
    using Publish = std::function<void(const lapilli::Json& event)>;
    using Log = std::function<void(const std::string& line)>;

    /** Tells what is written from now on. */
    WorkerEventRelay(store::EventFeed& feed, Publish publish, Log log);
    ~WorkerEventRelay() { stop(); }
    WorkerEventRelay(const WorkerEventRelay&) = delete;
    WorkerEventRelay& operator=(const WorkerEventRelay&) = delete;
    void stop();

private:
    void run();
    void pass();

    store::EventFeed& feed_;
    Publish publish_;
    Log log_;
    /** -1: not known yet. */
    std::int64_t seq_ = -1;
    std::int64_t next_sweep_ = 0;
    std::string problem_;
    std::mutex mutex_;
    std::condition_variable wake_;
    bool stopped_ = false;
    std::thread thread_;
};

} // namespace revisor::server
