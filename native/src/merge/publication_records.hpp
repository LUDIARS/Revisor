// Domain: remote-publication
// The small records around a local merge (stage 5e):
//   src/publication-state.mjs        published / deferred and the board's deferred list
//   src/pending-publish.mjs          refs/revisor/pending-publish/<sha256(id)> in the merge repository
//   src/merge-failure-log.mjs        the board message and the stderr record of a failed merge
//   src/previous-review-snapshot.mjs the fields partial verification reads of the previous review
//   src/review-restart-notice.mjs    the Concordia notice when a review starts over
//   src/publication-coordinator.mjs  one publication at a time (in process and, with a path, across processes)
#pragma once

#include "lapilli/json.hpp"

#include <functional>
#include <mutex>
#include <optional>
#include <ostream>
#include <string>
#include <vector>

namespace revisor::merge {

using lapilli::Json;

inline constexpr const char* kPublicationPublished = "published";
inline constexpr const char* kPublicationDeferred = "deferred";

/** isDeferredPublication(publication). */
bool is_deferred_publication(const Json* publication);

/** pendingPublishRef(localPrId): String(id) hashed. */
std::string pending_publish_ref(const Json& local_pr_id);
void remember_pending_publish(const std::string& root_path, const Json& local_pr_id, const std::string& merge_commit_sha);
void forget_pending_publish(const std::string& root_path, const Json& local_pr_id, const std::string& merge_commit_sha);
void delete_pending_publish_ref(const std::string& root_path, const std::string& ref, const std::string& merge_commit_sha);
/** listPendingPublishes(rootPath): [{ ref, mergeCommitSha }]. */
Json list_pending_publishes(const std::string& root_path);

/** errorText(error) of merge-failure-log: what the failure carries (message, or the stack). */
struct FailureText {
    std::string name = "Error";
    std::string message;
    /** error.stack when there is one (Node: "<name>: <message>\n    at ..."). */
    std::optional<std::string> stack;
    /** false for a thrown non-Error (String(error), name "Error"). */
    bool is_error = true;
};
/** mergeFailureMessage(error). */
std::string merge_failure_message(const FailureText& error);
/** writeMergeFailureLog: writes one JSON line and returns the record. */
Json write_merge_failure_log(const FailureText& error, const Json& repository, const Json& pull_request,
                             const Json& merge_root_path, const std::string& timestamp, std::ostream& stream);

/** previousReviewSnapshot(pullRequest): the copied fields, or null. */
Json previous_review_snapshot(const Json* pull_request);

/** reviewRestartMessage(pullRequest, reason). */
std::string review_restart_message(const Json& pull_request, const std::string& reason);
/** notifyReviewRestart: the notify result, or false when there is no session or base URL. */
Json notify_review_restart(const Json* pull_request, const std::string& reason, const Json* base_url,
                           const std::function<Json(const Json& message)>& notify);

/**
 * PublicationCoordinator: runs publications one after another; a failure does not block the next.
 * Thread-safety: thread-safe. Not reentrant: an operation must not call run() on the same coordinator.
 */
class PublicationCoordinator {
public:
    explicit PublicationCoordinator(std::optional<std::string> lock_path = std::nullopt);
    /** run(operation): the operation's own result or exception. */
    Json run(const std::function<Json()>& operation);
    [[nodiscard]] const std::optional<std::string>& lock_path() const noexcept { return lock_path_; }

private:
    std::optional<std::string> lock_path_;
    std::mutex chain_;
};

} // namespace revisor::merge
