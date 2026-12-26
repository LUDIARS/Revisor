// Domain: remote-publication
// The base branch against GitHub (stage 5e):
//   src/base-reconcile.mjs       take GitHub's commits into the local base (ff, or a clean merge commit)
//   src/review-base-refresh.mjs  the review's diff origin catches up with GitHub by fast-forward only
#pragma once

#include "cli/context.hpp"
#include "merge/github_port.hpp"

#include <iosfwd>
#include <string>

namespace revisor::merge {

struct ReconcileOptions {
    bool fast_forward_only = false;
    cli::Env env = cli::Env::current();
    CreateGitHubClient create_client = default_create_github_client();
    RemoteGit remote_git = default_remote_git();
};

/** reconcileBaseWithRemote: { action: none|fast_forward|merge|diverged, localSha, remoteSha }. */
Json reconcile_base_with_remote(const Json& repository, const std::string& base_ref, const ReconcileOptions& options);

/** The service log of refreshReviewBase (serviceLog to stderr by default). */
using MergeLog = std::function<void(const std::string& event, const Json& detail, const std::string& level)>;
MergeLog service_merge_log(const cli::Env& env, std::ostream& err);

/** refreshReviewBase: the reconcile result, or { action: "unavailable" } when it failed. */
Json refresh_review_base(const Json& repository, const std::string& base_ref, const ReconcileOptions& options,
                         const MergeLog& log,
                         const std::function<Json(const Json&, const std::string&, const ReconcileOptions&)>& reconcile =
                             reconcile_base_with_remote);

} // namespace revisor::merge
