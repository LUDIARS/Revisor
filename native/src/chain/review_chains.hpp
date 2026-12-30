// Domain: review-chain
// The ledger of the reviews a screen follows (AIFormat protocol/stateful-process-chain.md and chain-carriage.md,
// spec/interface/local-pr.md). It starts a review, builds the review's tree from the journal the worker writes, and
// answers with the envelope. A review that nobody started here gets a chain of its own, so that a page can follow it
// too. The rules of the protocol are Portus' ChainHost.
// One process has the ledger of a DB: until this one has it, every request is refused as CHAIN_UNAVAILABLE.
#pragma once

#include "chain/chain_store.hpp"
#include "chain/review_journal.hpp"
#include "chain/review_tree.hpp"
#include "store/exclusive_file.hpp"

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

/** A page's WebSocket. Both are called under the ledger's lock: they must return at once and not call the ledger. */
struct ScreenPort {
    std::function<void(const std::string& message)> send;
    std::function<void()> end;
};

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
    /** Goes on with the chains the last run of the server left, now or once the process that has them ends. */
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

    /** The chain of the PR's review that is under way, to read with the call "1". */
    std::optional<std::string> current(const std::string& local_pr_id);

    /** A page has connected. Returns its number for the next two. */
    std::uint64_t connect(ScreenPort port);
    /** One text message of the page. What is not about a chain is ignored. */
    void message(std::uint64_t screen, std::string_view text);
    /** The page is gone; its chains go on. */
    void disconnect(std::uint64_t screen);

    /** Answers the waiting requests, ends the thread and leaves the ledger to the next. The reviews go on. */
    void stop();

private:
    /** A review that is under way. */
    struct Follower {
        portus::ChainKey key;
        std::string job_id;
        std::string local_pr_id;
        ReviewTree review;
        /** The last fact that was applied. */
        std::int64_t seq = 0;
        /** Checks in a row that found the job over without a last fact. */
        int silent_checks = 0;
    };
    struct Screen {
        ScreenPort port;
        /** The requests that wait for an answer or a push. */
        std::set<std::uint32_t> requests;
    };
    struct Request; // what start() was asked for
    using Lock = std::unique_lock<std::mutex>;

    std::int64_t now() const { return options_.now(); }
    bool serving() const { return host_.has_value() && !stopped_; }
    /** Takes the ledger and reads it back, unless another process has it. */
    bool take_over();
    /** Logs `problem` once for as long as it lasts. */
    void report(const std::string& problem);
    void resume();
    void resume(const StoredChain& chain);
    std::optional<portus::ChainHttpAnswer> parse(const std::string& local_pr_id, std::string_view body, Request& request) const;
    portus::ChainHttpAnswer begin(Lock& lock, Request& request);
    portus::ChainDestination open_slot();
    portus::ChainHttpAnswer wait(Lock& lock, const portus::ChainDestination& to);
    void follow(Follower follower, std::int64_t up_to_ms);
    /** Delivers the answers and saves what has to be saved, until nothing is left to do. */
    void carry(portus::ChainHostOutput out);
    void deliver(const portus::ChainOutgoing& frame);
    void screen_request(std::uint64_t id, Screen& screen, const portus::ChainScreenMessage& message);
    void end_screen(std::uint64_t id);
    void adopt(const std::string& job_id);
    void adopt_new_reviews(const std::vector<ReviewFact>& facts);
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
    std::string owner_path_;
    std::unique_ptr<store::ExclusiveFile> owner_; // held from before the first read to after the last write
    std::optional<portus::ChainHost> host_;       // while owner_ is held and the chains are read back
    std::set<portus::ChainKey> known_;    // in store_
    std::set<portus::ChainKey> starting_; // start_review is running for them
    std::vector<Follower> followers_;
    std::map<std::uint64_t, std::optional<portus::ChainHttpAnswer>> slots_;
    std::map<std::uint64_t, Screen> screens_;
    /** Numbers the slots and the screens: both are connections to the host. */
    std::uint64_t next_slot_ = 1;
    /** Jobs that were queued while a request was starting a review: one of them may be its own. */
    std::vector<std::string> unclaimed_;
    std::int64_t journal_seq_ = 0;
    std::int64_t next_check_ = 0;
    std::int64_t next_sweep_ = 0;
    std::string problem_;
    bool stopped_ = false;
    std::thread thread_;
};

} // namespace revisor::chain
