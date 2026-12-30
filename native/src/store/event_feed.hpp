// Domain: persistent-review-state
// The changes of the state DB that another process has to tell the pages. The review worker writes PR records in a
// process of its own; what its store says of them (LocalPrStoreOptions::on_event) goes into this table, and the server
// passes the rows on to the open pages. The Node version sends them over the KVS (src/kvs/pr-change-feed.mjs).
#pragma once

#include "store/db_port.hpp"
#include "store/revisor_db.hpp"

#include "lapilli/json.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace revisor::store {

/** The table `state_events` of the state DB. A row is a hint to read again, not a record: it is deleted within hours. */
class EventFeed {
public:
    using Clock = std::function<std::int64_t()>;
    struct Item {
        std::int64_t seq = 0;
        lapilli::Json event;
    };

    /** Opens `state_path` on first use. */
    explicit EventFeed(std::string state_path, DbTarget target = {}, Clock now = {});

    void publish(const lapilli::Json& event);
    /** Oldest first. */
    std::vector<Item> after(std::int64_t seq, std::size_t limit = 500);
    /** The newest seq; 0 when there is none. */
    std::int64_t last();
    /** Deletes what is older than `ts` (Unix ms). */
    void forget_before(std::int64_t ts);

private:
    Db& db();

    std::string path_;
    DbTarget target_;
    Clock now_;
    std::mutex mutex_;
    std::unique_ptr<Db> db_;
};

} // namespace revisor::store
