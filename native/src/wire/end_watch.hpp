// Domain: service-link
// Waits, before the server stops, until the last state of the chains that ended is in the ledger: ChainService::stop drops
// what it has not written yet, and work that is done would read "interrupted" after a restart.
#pragma once

#include <celeritas/chain_service.hpp>
#include <portus/chain_host.hpp>

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <set>
#include <utility>

namespace revisor::wire {

/** Thread-safety: thread-safe. */
class EndWatch {
public:
    /** `advance`, noting the chains it ends. Not used after this object is gone. */
    celeritas::ChainService::Advance watching(celeritas::ChainService::Advance advance) {
        return [this, advance = std::move(advance)](const portus::ChainKey& key,
                                                    const std::function<void(portus::ChainTree& tree, std::int64_t now_ms)>& act) {
            return advance(key, [&](portus::ChainTree& tree, std::int64_t now_ms) {
                const bool open = !tree.finished();
                act(tree, now_ms);
                if (!open || !tree.finished()) return;
                const std::lock_guard lock(mutex_);
                ending_.insert(key);
            });
        };
    }
    void saved(const portus::ChainRecord& record) {
        if (record.finished_at_ms) forgotten(record.key);
    }
    void forgotten(const portus::ChainKey& key) {
        const std::lock_guard lock(mutex_);
        ending_.erase(key);
        written_.notify_all();
    }
    /** Until all are written, or `limit` has passed. */
    void wait(std::chrono::milliseconds limit) {
        std::unique_lock lock(mutex_);
        written_.wait_for(lock, limit, [this] { return ending_.empty(); });
    }

private:
    std::mutex mutex_;
    std::condition_variable written_;
    std::set<portus::ChainKey> ending_;
};

} // namespace revisor::wire
