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
    /**
     * Before start(): goes on with a chain that the last run of the server left under way; `chains` has it from then on.
     * False when it cannot go on, and nothing of it is left.
     */
    [[nodiscard]] bool resume(const portus::ChainRecord& record, celeritas::ChainService& chains);
    /** Before the first request. */
    void start(celeritas::ChainService::Advance advance);
    /** Takes no more requests. Does not wait; the reviews go on. */
    void close();
    /** Closes, and waits for the submission that runs. May be called again. */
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
    /** The units that a chain has as soon as it begins. */
    static void open(bool submission, portus::ChainTree& tree, std::int64_t at);
    /** The unit of the review that follows, or "" when the pull request was reviewed already. */
    static std::string accept(portus::ChainTree& tree, const portus::Json& result, portus::UnitEffect effect, const portus::Json& data,
                              bool reviewed, std::int64_t at);
    void follow(const portus::ChainKey& key, const std::string& job_id, const std::string& unit);
    void read_journal();
    static void apply(portus::ChainTree& tree, Follower& follower, const std::vector<chain::ReviewFact>& facts);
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
    std::vector<Follower> followers_;
    std::int64_t journal_seq_ = 0;
    bool stopped_ = false;
    std::thread runner_;
    std::thread watcher_;
};

} // namespace revisor::wire
