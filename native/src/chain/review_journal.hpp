// Domain: review-chain
// What happened in each review, in order (spec/interface/local-pr.md, local-pr.review). The worker is a process of
// its own, so the server learns of a review's progress from this table of the state DB. The rows are only ever added:
// the unit tree of a review (review_tree.hpp) is a function of them, so a restarted server builds the same tree again.
#pragma once

#include "store/db_port.hpp"
#include "store/revisor_db.hpp"

#include "lapilli/json.hpp"

#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace revisor::chain {

using lapilli::Json;

/** `type` of a fact. The other fields are in the comment of each; every fact may carry `data`, the chain's data. */
namespace fact_type {
inline constexpr std::string_view queued = "queued"; // lane, ahead?
inline constexpr std::string_view begun = "begun";   // step
inline constexpr std::string_view ended = "ended";   // step, result?
inline constexpr std::string_view verdict = "verdict"; // checkStatus, reasons (a count)
inline constexpr std::string_view closed = "closed"; // nothing more follows
inline constexpr std::string_view failed = "failed"; // the review ended without a verdict
inline constexpr std::string_view superseded = "superseded"; // another review, or another head, took its place
} // namespace fact_type

struct ReviewFact {
    /** Rises over all jobs, in the order the facts were committed. */
    std::int64_t seq = 0;
    /** Unix ms. */
    std::int64_t at_ms = 0;
    std::string job_id;
    Json body;
};

/** The table `review_facts` of the state DB. Thread-safety: thread-safe. */
class ReviewJournal {
public:
    using Clock = std::function<std::int64_t()>;
    /** Opens `state_path` on first use. */
    explicit ReviewJournal(std::string state_path, store::DbTarget target = {}, Clock now = {});

    void add(const std::string& job_id, const Json& body);
    /** The facts of every job after `seq`, oldest first, at most `limit`. */
    std::vector<ReviewFact> after(std::int64_t seq, std::size_t limit = 1000);
    /** The newest seq; 0 when there is none. */
    std::int64_t last();
    std::vector<ReviewFact> of_job(const std::string& job_id);
    /** Deletes the jobs whose last fact is older than `ts`. */
    void forget_quiet_since(std::int64_t ts);
    void close();

private:
    store::Db& db();
    std::vector<ReviewFact> read(std::string_view condition, const store::Params& params);
    std::string path_;
    store::DbTarget target_;
    Clock now_;
    std::mutex mutex_;
    std::unique_ptr<store::Db> db_;
};

} // namespace revisor::chain
