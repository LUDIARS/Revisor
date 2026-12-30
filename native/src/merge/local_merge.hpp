// Domain: remote-publication
// The local squash merge (stage 5e): src/local-merge.mjs. Re-lands the reviewed head on the
// current base in a scratch worktree, scans the exact commit that will land, publishes it (to
// GitHub, deferred, or by the GitHub Workflow push) and only then advances the local base.
#pragma once

#include "cli/context.hpp"
#include "common/node_process.hpp"
#include "merge/base_reconcile.hpp"
#include "merge/git_publication.hpp"
#include "merge/merge_progress.hpp"
#include "merge/release_publisher.hpp"
#include "worker/merge_repository.hpp"

#include <functional>
#include <string>

namespace revisor::merge {

/** allowsMergeIndexLockRecovery({ autoMerge, bypass, allowSystemFailureOverride, pullRequest, headSha }). */
bool allows_merge_index_lock_recovery(bool auto_merge, const Json& bypass, bool allow_system_failure_override,
                                      const Json& pull_request, const std::string& head_sha);

/** The pre-merge security scan: { status: passed|skipped|findings|error, ... }. */
using MergeScan = std::function<Json(const std::string& worktree_path, const std::string& diff_base, const cli::Env& env)>;
MergeScan default_merge_scan();

/** publishMergedPullRequest, replaceable. */
using Publish = std::function<Json(const PublishRequest& request)>;

/** The structured stage record (serviceLog). Node's call without a level is "info". */
using MergeEventLog = MergeLog;

struct SquashMergeRequest {
    Json repository;
    Json pull_request;
    cli::Env env = cli::Env::current();
    MergeScan scan = default_merge_scan();
    Publish publish = publish_merged_pull_request;
    /** Used by the default publish and readPublishedBase. */
    CreateGitHubClient create_client = default_create_github_client();
    RemoteGit remote_git = default_remote_git();
    PlainPush plain_push = default_plain_push();
    bool defer_push = false;
    bool auto_merge = false;
    bool allow_system_failure_override = false;
    /** Null unless this is a bypass merge (any truthy value). */
    Json bypass;
    /** Empty: GitHub through create_client and remote_git. */
    ReadPublishedBase read_published_base;
    /** The one-line human notice (stderr "Revisor: ..." by default). */
    std::function<void(const std::string&)> log;
    /** Empty: serviceLog to stderr. */
    MergeEventLog log_event;
    /** Empty: reconcileBaseWithRemote through create_client and remote_git. */
    std::function<Json(const Json& repository, const std::string& base_ref, const cli::Env& env)> reconcile_base;
    /** recoverMergeIndexLock's platform and Structor call (process.platform / runProcess by default). */
    bool windows = node_process::is_windows();
    decltype(worker::IndexLockRecovery::execute) index_lock_execute;
    /** Null: nobody follows. Outlives the call. */
    MergeProgress* progress = nullptr;
};

/**
 * squashMergeLocalPullRequest: the publication record, or the base SHA (a string) when the head
 * has nothing left to land. Retries once after reconciling a base GitHub moved independently.
 */
Json squash_merge_local_pull_request(const SquashMergeRequest& request);

} // namespace revisor::merge
