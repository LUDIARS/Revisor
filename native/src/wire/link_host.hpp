// Domain: service-link
// Everything behind the link between services: the ledger of its chains, the operations, and the link itself.
#pragma once

#include "store/db_port.hpp"
#include "store/revisor_db.hpp"
#include "wire/chain_ledger.hpp"
#include "wire/crew.hpp"
#include "wire/merge_chains.hpp"
#include "wire/query_chains.hpp"
#include "wire/reads.hpp"
#include "wire/review_orders.hpp"
#include "wire/service_link.hpp"
#include "wire/state_feed.hpp"
#include "wire/writes.hpp"

#include <celeritas/chain_service.hpp>

#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace revisor::wire {

struct LinkHostOptions {
    cli::ServiceLinkConfig config;
    std::string state_path;
    store::DbTarget target;
    ReadSources reads;
    MergeSources merges;
    ReviewSources reviews;
    QuerySources queries;
    WriteSources writes;
    /** What state.wait watches. */
    std::function<StateMark()> state_mark;
    Log log;
    /** As in ServiceLinkOptions. */
    std::string local_name{};
    std::string cernere_local_name{};
    StateFeedTimes state_times{};
};

/** Thread-safety: thread-safe. */
class LinkHost {
public:
    /** Throws std::runtime_error when it cannot open; the text never holds the key. */
    explicit LinkHost(LinkHostOptions options);
    ~LinkHost() { stop(); }
    LinkHost(const LinkHost&) = delete;
    LinkHost& operator=(const LinkHost&) = delete;

    [[nodiscard]] const std::string& key_sha256() const { return link_->key_sha256(); }
    /** Takes no more requests, waits for what runs and keeps the chains. May be called again. */
    void stop();

private:
    std::unique_ptr<celeritas::ChainService> make_service();
    void take_back(const portus::ChainRecord& record);

    const Log log_;
    ChainLedger ledger_;
    chain::ReviewJournal journal_;
    MergeChains merges_;
    ReviewOrders reviews_;
    QueryChains queries_;
    /** The writes that answer once. */
    Crew writers_;
    StateFeed feed_;
    /** The callers that wait for a change. */
    Crew waiters_;
    std::unique_ptr<celeritas::ChainService> chains_;
    std::unique_ptr<ServiceLink> link_;
};

} // namespace revisor::wire
