// Domain: review-plan
// The server's write and release calls on several review contexts, so a merge that takes minutes holds up
// neither a submission nor a read. Each lane is a ReviewContext of its own (its own store connections) and
// runs one call at a time; SQLite and the lock files keep the lanes consistent, as they already do between
// the server and its worker. What only lives in memory (the publication order, the running merges) is shared.
#pragma once

#include "service/review_context.hpp"

#include <array>
#include <memory>
#include <optional>
#include <string_view>

namespace revisor::service {

/** Thread-safety: call() is thread-safe. */
class ReviewLanes {
public:
    /** `options` for every lane; without a coordination, the lanes share the first one's. */
    explicit ReviewLanes(ReviewContextOptions options);

    /** ReviewContext::call on the lane of `name`. */
    std::optional<Json> call(std::string_view name, const Json& args);
    /** ReviewContext::merge on the lane of the merges. */
    Json merge(const std::string& id, const Json& options, merge::MergeProgress& progress);
    /** Whether a merge of the pull request is running in this process. */
    bool merging(const std::string& id) const;

private:
    enum Lane : std::size_t {
        kAdmission, // submit, retry, promote, register: short local git and one job row
        kClosing,   // close waits for the lifecycle lock a merge holds
        kReading,   // changes, release state: git log over the history
        kPublishing, // merge, sweep, publish-pending, releases: in publication order anyway
        kLaneCount,
    };
    static Lane lane_of(std::string_view name);

    std::array<std::unique_ptr<ReviewContext>, kLaneCount> lanes_;
};

} // namespace revisor::service
