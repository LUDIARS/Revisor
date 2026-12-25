// Domain: review-plan
#include "service/review_lanes.hpp"

namespace revisor::service {

ReviewLanes::ReviewLanes(ReviewContextOptions options) {
    for (std::unique_ptr<ReviewContext>& lane : lanes_) {
        lane = std::make_unique<ReviewContext>(options);
        options.coordination = lane->coordination();
    }
}

ReviewLanes::Lane ReviewLanes::lane_of(std::string_view name) {
    if (name == "localPrService.closePullRequest") return kClosing;
    if (name == "collectRepositoryChanges" || name == "releaseService.releaseState" || name == "releaseService.listProjects") {
        return kReading;
    }
    if (name == "localPrService.mergePullRequest" || name == "localPrService.sweepAutoMerge" || name == "publishPending"
        || name == "releaseService.initialize" || name == "releaseService.release") {
        return kPublishing;
    }
    return kAdmission;
}

std::optional<Json> ReviewLanes::call(std::string_view name, const Json& args) {
    return lanes_[lane_of(name)]->call(name, args);
}

} // namespace revisor::service
