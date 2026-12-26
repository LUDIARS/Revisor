// Domain: ui-http-boundary
#include "server/worker_event_relay.hpp"

#include "common/js_date.hpp"
#include "common/js_ops.hpp"

#include <chrono>
#include <set>
#include <utility>

namespace revisor::server {

namespace {

constexpr auto kInterval = std::chrono::milliseconds(250);
constexpr std::int64_t kSweepMs = 10LL * 60 * 1000;
constexpr std::int64_t kKeepMs = 60LL * 60 * 1000;

} // namespace

std::vector<lapilli::Json> latest_of_each(std::vector<store::EventFeed::Item> items) {
    std::vector<lapilli::Json> out;
    std::set<std::string> told;
    for (auto item = items.rbegin(); item != items.rend(); ++item) {
        const lapilli::Json* id = js::get(&item->event, "pullRequestId");
        const std::string key = js::nullish(id) ? js::to_string(js::get(&item->event, "type")) : "pr " + js::to_string(id);
        if (told.insert(key).second) out.insert(out.begin(), std::move(item->event));
    }
    return out;
}

WorkerEventRelay::WorkerEventRelay(store::EventFeed& feed, Publish publish, Log log)
    : feed_(feed), publish_(std::move(publish)), log_(std::move(log)), thread_([this] { run(); }) {}

void WorkerEventRelay::stop() {
    {
        const std::lock_guard lock(mutex_);
        stopped_ = true;
    }
    wake_.notify_all();
    if (thread_.joinable()) thread_.join();
}

void WorkerEventRelay::pass() {
    if (seq_ < 0) seq_ = feed_.last();
    std::vector<store::EventFeed::Item> items = feed_.after(seq_);
    if (!items.empty()) seq_ = items.back().seq;
    for (const lapilli::Json& event : latest_of_each(std::move(items))) publish_(event);
    const auto now = static_cast<std::int64_t>(js::now_millis());
    if (now >= next_sweep_) {
        next_sweep_ = now + kSweepMs;
        feed_.forget_before(now - kKeepMs);
    }
}

void WorkerEventRelay::run() {
    std::unique_lock lock(mutex_);
    while (!stopped_) {
        lock.unlock();
        try {
            pass();
            problem_.clear();
        } catch (const std::exception& error) {
            // The feed is read again at the next pass; the pages read the list by themselves when they connect.
            if (problem_ != error.what()) log_(std::string("Revisor could not read what the worker changed: ") + error.what());
            problem_ = error.what();
        }
        lock.lock();
        wake_.wait_for(lock, kInterval, [this] { return stopped_; });
    }
}

} // namespace revisor::server
