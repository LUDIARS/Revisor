// Domain: persistent-review-state
#include "store/event_feed.hpp"

#include "common/js_date.hpp"

#include <utility>

namespace revisor::store {

namespace {

constexpr const char* kSchema = "CREATE TABLE IF NOT EXISTS state_events (\n"
                                "  seq INTEGER PRIMARY KEY AUTOINCREMENT,\n"
                                "  at INTEGER NOT NULL,\n"
                                "  body TEXT NOT NULL\n"
                                ")";

} // namespace

EventFeed::EventFeed(std::string state_path, DbTarget target, Clock now)
    : path_(std::move(state_path)), target_(std::move(target)),
      now_(now ? std::move(now) : Clock([] { return static_cast<std::int64_t>(js::now_millis()); })) {}

Db& EventFeed::db() {
    if (!db_) {
        auto opened = open_revisor_db(path_, target_);
        opened->exec(kSchema);
        db_ = std::move(opened);
    }
    return *db_;
}

void EventFeed::publish(const lapilli::Json& event) {
    const std::lock_guard lock(mutex_);
    db().exec("INSERT INTO state_events (at, body) VALUES (?, ?)", {now_(), lapilli::json::stringify(event)});
}

std::vector<EventFeed::Item> EventFeed::after(std::int64_t seq, std::size_t limit) {
    const std::lock_guard lock(mutex_);
    std::vector<Item> items;
    for (const Row& row : db().query("SELECT seq, body FROM state_events WHERE seq > ? ORDER BY seq LIMIT ?",
                                     {seq, static_cast<std::int64_t>(limit)})) {
        items.push_back({row.integer("seq"), lapilli::json::parse(row.text("body"))});
    }
    return items;
}

std::int64_t EventFeed::last() {
    const std::lock_guard lock(mutex_);
    return db().query("SELECT COALESCE(MAX(seq), 0) AS seq FROM state_events").front().integer("seq");
}

void EventFeed::forget_before(std::int64_t ts) {
    const std::lock_guard lock(mutex_);
    db().exec("DELETE FROM state_events WHERE at < ?", {ts});
}

} // namespace revisor::store
