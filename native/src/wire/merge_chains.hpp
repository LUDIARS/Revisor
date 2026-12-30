// Domain: service-link
// @spec local-pr.merge
// A merge another service asks for, as a chain (spec/interface/local-pr.md, local-pr.merge): it is answered at once and
// followed step by step. The merge itself is the one of the HTTP API, and they all run one after the other.
#pragma once

#include "merge/merge_progress.hpp"
#include "wire/contract.hpp"

#include "lapilli/json.hpp"

#include <celeritas/chain_service.hpp>
#include <portus/chain_host.hpp>

#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace revisor::wire {

/** Called from several threads; each outlives the chains. */
struct MergeSources {
    /** The decided record of one pull request, or null. */
    std::function<lapilli::Json(const std::string& id)> pull_request;
    /** Whether any merge of it is running. */
    std::function<bool(const std::string& id)> merging;
    /**
     * localPrService.mergePullRequest(id, { headSha, deferPush }), followed. Throws js::ThrownError with a code of
     * common/failure_code.hpp for what the caller can tell apart.
     */
    std::function<lapilli::Json(const std::string& id, const lapilli::Json& options, merge::MergeProgress& progress)> merge;
};

/** Thread-safety: thread-safe. */
class MergeChains {
public:
    MergeChains(MergeSources sources, Log log, std::chrono::milliseconds turn_limit = std::chrono::minutes(10));
    ~MergeChains() { stop(); }
    MergeChains(const MergeChains&) = delete;
    MergeChains& operator=(const MergeChains&) = delete;

    static portus::ChainOperation declaration();
    celeritas::ChainEntrance entrance();
    /** Before the first request. */
    void start(celeritas::ChainService::Advance advance);
    /** Takes no more merges and gives up those that still wait for their turn. Does not wait. */
    void close();
    /** Closes, and waits for the merge that runs. May be called again. */
    void stop();

private:
    struct Order;
    class Job;
    using JobPtr = std::shared_ptr<Job>;

    std::optional<celeritas::Refusal> check(const celeritas::Request& request);
    void begin(const portus::ChainKey& key, const celeritas::Request& request);
    void run();
    void run(const JobPtr& job);
    /** Gives up the merges whose turn does not come in time. */
    void watch();
    void release(const JobPtr& job);

    const MergeSources sources_;
    const Log log_;
    const std::chrono::milliseconds turn_limit_;
    celeritas::ChainService::Advance advance_;
    std::mutex mutex_;
    std::condition_variable wake_;
    std::deque<JobPtr> queue_;
    /** Those that wait for their turn: queued, or behind a merge of the HTTP API. */
    std::vector<JobPtr> waiting_;
    /** The pull requests that have a chain under way. */
    std::set<std::string> busy_;
    bool stopped_ = false;
    std::thread runner_;
    std::thread watcher_;
};

} // namespace revisor::wire
