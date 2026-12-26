// Domain: node-semantics
// The `code` an error response carries beside its text (spec/interface/README.md, エラー): the code
// is set where the error is thrown, so a caller tells failures apart without reading the text.
#pragma once

namespace revisor::failure_code {

inline constexpr const char* invalid_argument = "REVISOR_INVALID_ARGUMENT";
inline constexpr const char* forbidden = "REVISOR_FORBIDDEN";
inline constexpr const char* repository_not_found = "REVISOR_REPOSITORY_NOT_FOUND";
inline constexpr const char* local_pr_not_found = "REVISOR_LOCAL_PR_NOT_FOUND";
inline constexpr const char* base_mismatch = "REVISOR_BASE_MISMATCH";
inline constexpr const char* pr_not_open = "REVISOR_PR_NOT_OPEN";
inline constexpr const char* pr_already_merged = "REVISOR_PR_ALREADY_MERGED";
inline constexpr const char* not_queued = "REVISOR_NOT_QUEUED";
inline constexpr const char* fast_lane_unavailable = "REVISOR_FAST_LANE_UNAVAILABLE";
inline constexpr const char* review_in_progress = "REVISOR_REVIEW_IN_PROGRESS";
inline constexpr const char* merge_in_progress = "REVISOR_MERGE_IN_PROGRESS";
/** The review has not passed (or a person has to decide first). */
inline constexpr const char* gate_not_passed = "REVISOR_GATE_NOT_PASSED";
inline constexpr const char* merge_conflict = "REVISOR_MERGE_CONFLICT";
inline constexpr const char* stale_review = "REVISOR_STALE_REVIEW";
/** The title or the body holds a confidential term, or that could not be checked. */
inline constexpr const char* message_blocked = "REVISOR_MESSAGE_BLOCKED";
inline constexpr const char* security_blocked = "REVISOR_SECURITY_BLOCKED";
inline constexpr const char* scan_failed = "REVISOR_SCAN_FAILED";
inline constexpr const char* base_moved = "REVISOR_BASE_MOVED";
inline constexpr const char* push_rejected = "REVISOR_PUSH_REJECTED";
/** The pull request has another head than the caller judged. */
inline constexpr const char* head_changed = "REVISOR_HEAD_CHANGED";
/** The head or the base of a submission cannot be read. */
inline constexpr const char* head_not_found = "REVISOR_HEAD_NOT_FOUND";
/** A version given to a read of the changes is not one of the repository. */
inline constexpr const char* revision_not_found = "REVISOR_REVISION_NOT_FOUND";
/** The submission touches the version file, which only a release does. */
inline constexpr const char* version_changed = "REVISOR_VERSION_CHANGED";
/** The turn to publish did not come in time. */
inline constexpr const char* publication_busy = "REVISOR_PUBLICATION_BUSY";

} // namespace revisor::failure_code
