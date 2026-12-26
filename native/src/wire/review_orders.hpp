// Domain: service-link
// @spec local-pr.submit
// A submission, or another review of a pull request, that a service asks for as a chain (spec/interface/local-pr.md,
// local-pr.submit and local-pr.review). The review itself runs in the worker; its journal tells how it goes.
//
// A review outlives this process, so a chain that was under way when the server ended is not closed: the caller finds
// no chain, sends the same request again, as the protocol has it do, and gets the same tree, from the stored
// acceptance and the journal.
#pragma once

#include "chain/review_journal.hpp"
#include "chain/review_tree.hpp"
#include "wire/chain_ledger.hpp"
#include "wire/contract.hpp"

#include "lapilli/json.hpp"

#include <celeritas/chain_service.hpp>
#include <portus/chain_host.hpp>

#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace revisor::wire {

/** Called from several threads; each outlives the chains. */
struct ReviewSources {
    /** The decided record of one pull request, or null. */
    std::function<lapilli::Json(const std::string& id)> pull_request;
    /** Throws js::ThrownError with a code when the submission names what is not there. Reads no git. */
    std::function<void(const lapilli::Json& submission)> admit;
    /** localPrService.submitPullRequest: the record, with the `jobId` of its review while that runs. */
    std::function<lapilli::Json(const lapilli::Json& submission)> submit;
    /** Throws js::ThrownError with a code when no lane is kept free for it. */
    std::function<void()> fast_lane;
    /** localPrService.retryPullRequest(id, { fastLane, noticeSessionId? }). */
    std::function<lapilli::Json(const std::string& id, const lapilli::Json& options)> retry;
};

/** Thread-safety: thread-safe. */
class ReviewOrders {
public:
    /** `ledger` and `journal` outlive it. */
    ReviewOrders(ReviewSources sources, ChainLedger& ledger, chain::ReviewJournal& journal, Log log);
    ~ReviewOrders() { stop(); }
    ReviewOrders(const ReviewOrders&) = delete;
    ReviewOrders& operator=(const ReviewOrders&) = delete;

    static portus::ChainOperation submit_declaration();
    static portus::ChainOperation review_declaration();
    std::vector<celeritas::ChainEntrance> entrances();
    /** Before start(): a chain the last run of the server left under way. */
    void resume(const portus::ChainRecord& record);
    /**
     * The request that started the chain a ReadChain asks for, when the last run of the server left it and no one has
     * taken it up yet. Entering it again, with the reply of the ReadChain, answers with the chain as it stands.
     */
    std::optional<celeritas::Request> left_request(const celeritas::Request& read);
    /** Before the first request. */
    void start(celeritas::ChainService::Advance advance);
    /** The reviews go on. May be called again. */
    void stop();

private:
    struct Order {
        portus::ChainKey key;
        bool submission = false;
        /** The submission as the service takes it, or { id, options } of the retry. */
        lapilli::Json input;
    };
    struct Follower {
        portus::ChainKey key;
        std::string job_id;
        /** The unit of the review below a submission; empty for a review of its own. */
        std::string unit;
        chain::ReviewTree review;
        std::int64_t seq = 0;
    };
    using Act = std::function<void(portus::ChainTree& tree, std::int64_t now)>;

    static Order read(bool submission, const portus::Json& params);
    std::optional<celeritas::Refusal> check(bool submission, const celeritas::Request& request);
    void look_at(const Order& order) const;
    void begin(bool submission, const portus::ChainKey& key, const celeritas::Request& request);
    void run();
    void run(const Order& order);
    void submit(const Order& order);
    void retry(const Order& order);
    /** Builds the chain again up to where its review begins. False when it had not come that far. */
    bool rebuild(const Order& order, const portus::ChainRecord& record);
    void accepted(const Order& order, const portus::Json& result, portus::UnitEffect effect, const portus::Json& data,
                  const std::string& job_id, std::optional<std::int64_t> at);
    void follow(const portus::ChainKey& key, const std::string& job_id, const std::string& unit);
    void read_journal();
    /** False when the chain is over. */
    bool apply(Follower& follower, const std::vector<chain::ReviewFact>& facts);
    void watch();

    const ReviewSources sources_;
    ChainLedger& ledger_;
    chain::ReviewJournal& journal_;
    const Log log_;
    celeritas::ChainService::Advance advance_;
    std::mutex mutex_;
    std::condition_variable wake_;
    std::deque<Order> queue_;
    std::map<portus::ChainKey, portus::ChainRecord> resumable_;
    std::vector<Follower> followers_;
    std::int64_t journal_seq_ = 0;
    bool stopped_ = false;
    std::thread runner_;
    std::thread watcher_;
};

} // namespace revisor::wire
