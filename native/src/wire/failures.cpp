// Domain: service-link
#include "wire/failures.hpp"

#include "common/failure_code.hpp"

#include <algorithm>
#include <array>

namespace revisor::wire {
namespace {

constexpr std::array<KnownFailure, 13> kKnown{{
    {failure_code::invalid_argument, ErrorCode::InvalidArgument, "invalid-argument"},
    {failure_code::forbidden, ErrorCode::Forbidden, "forbidden"},
    {failure_code::repository_not_found, ErrorCode::RepositoryNotFound, "repository-not-found"},
    {failure_code::base_mismatch, ErrorCode::BaseMismatch, "base-mismatch"},
    {failure_code::fast_lane_unavailable, ErrorCode::FastLaneUnavailable, "fast-lane-unavailable"},
    {failure_code::not_queued, ErrorCode::NotQueued, "not-queued"},
    {failure_code::local_pr_not_found, ErrorCode::LocalPrNotFound, "local-pr-not-found"},
    {failure_code::pr_not_open, ErrorCode::PrNotOpen, "pr-not-open"},
    {failure_code::pr_already_merged, ErrorCode::PrAlreadyMerged, "pr-already-merged"},
    {failure_code::review_in_progress, ErrorCode::ReviewInProgress, "review-in-progress"},
    {failure_code::merge_in_progress, ErrorCode::MergeInProgress, "merge-in-progress"},
    {failure_code::head_not_found, ErrorCode::InvalidArgument, "head-not-found"},
    {failure_code::version_changed, ErrorCode::InvalidArgument, "version-changed"},
}};

} // namespace

const KnownFailure* known_failure(const std::string& code) {
    const auto found = std::ranges::find(kKnown, std::string_view(code), &KnownFailure::code);
    return found == kKnown.end() ? nullptr : &*found;
}

} // namespace revisor::wire
