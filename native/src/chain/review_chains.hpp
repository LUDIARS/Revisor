// Domain: review-chain
// The ledger of the reviews a screen follows (AIFormat protocol/stateful-process-chain.md and chain-carriage.md,
// spec/interface/local-pr.md). It starts a review, builds the review's tree from the journal the worker writes, and
// answers with the envelope. The rules of the protocol are Portus' ChainHost.
#pragma once

#include "chain/chain_store.hpp"
#include "chain/review_journal.hpp"
#include "chain/review_tree.hpp"

#include <portus/chain_host.hpp>
#include <portus/chain_json.hpp>

#include <condition_variable>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace revisor::chain {

struct ReviewChainsOptions {
    std::string state_path;
    store::DbTarget target;
    /**
     * localPrService.retryPullRequest(id, { fastLane, noticeSessionId? }): the PR's record with the `jobId` of the new
     * review. A js::ThrownError with a code is an answer to the caller.
     */
    std::function<Json(const std::string& local_pr_id, const Json& options)> start_review;
    /** Whether the job is neither queued nor running and no worker is left that may still write about it. */
    std::function<bool(const std::string& job_id)> is_over;
    /** Unix ms. */
    ReviewJournal::Clock now;
    std::function<void(const std::string& line)> log;
};

/**
 * Thread-safety: thread-safe. A request thread waits in start() for at most the chain's `waitMs`; the journal is read on
 * a thread of the ledger.
 */
class ReviewChains {
public:
    /** Goes on with the chains the last run of the server left. */
    explicit ReviewChains(ReviewChainsOptions options);
    ~ReviewChains() { stop(); }
    ReviewChains(const ReviewChains&) = delete;
    ReviewChains& operator=(const ReviewChains&) = delete;

    /** POST /api/local-prs/{id}/retry with a `ctx`. */
    portus::ChainHttpAnswer start(const std::string& local_pr_id, std::string_view body);
    /** GET /api/chains/{chain}/{call}?{query} */
    portus::ChainHttpAnswer read(std::string_view chain, std::string_view call, std::string_view query);
    /** POST /api/chains/{chain}/{call}/cancel */
    portus::ChainHttpAnswer cancel(std::string_view chain, std::string_view call, std::string_view body);

    /** Answers the waiting requests and ends the thread. The reviews go on. */
    void stop();

private:
    /** A review that is under way. */
    struct Follower {
        portus::ChainKey key;
        std::string job_id;
        ReviewTree review;
        /** The last fact that was applied. */
        std::int64_t seq = 0;
        /** Checks in a row that found the job over without a last fact. */
        int silent_checks = 0;
    };
    struct Request; // what start() was asked for
    using Lock = std::unique_lock<std::mutex>;

    std::int64_t now() const { return options_.now(); }
    void resume();
    void resume(const StoredChain& chain);
    std::optional<portus::ChainHttpAnswer> parse(const std::string& local_pr_id, std::string_view body, Request& request) const;
    portus::ChainHttpAnswer begin(Lock& lock, Request& request);
    portus::ChainDestination open_slot();
    portus::ChainHttpAnswer wait(Lock& lock, const portus::ChainDestination& to);
    void follow(Follower follower, std::int64_t up_to_ms);
    /** Delivers the answers and saves what has to be saved, until nothing is left to do. */
    void carry(portus::ChainHostOutput out);
    void save(const portus::ChainKey& key, portus::ChainHostOutput& out);
    void read_journal();
    void drop_finished();
    void look_for_silent_jobs();
    void run();
    void pass();

    ReviewChainsOptions options_;
    ReviewJournal journal_;
    std::mutex mutex_;
    std::condition_variable wake_;     // the ledger's thread
    std::condition_variable answered_; // the request threads
    ChainStore store_;
    portus::ChainHost host_;
    std::set<portus::ChainKey> known_;    // in store_
    std::set<portus::ChainKey> starting_; // start_review is running for them
    std::vector<Follower> followers_;
    std::map<std::uint64_t, std::optional<portus::ChainHttpAnswer>> slots_;
    std::uint64_t next_slot_ = 1;
    std::int64_t journal_seq_ = 0;
    std::int64_t next_check_ = 0;
    std::int64_t next_sweep_ = 0;
    std::string problem_;
    bool stopped_ = false;
    std::thread thread_;
};

} // namespace revisor::chain
