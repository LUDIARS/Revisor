// Domain: remote-publication
// Sending a merge to GitHub (stage 5e):
//   src/git-publication.mjs        release tags, the private prepared-merge ref, the checked push
//   src/plain-git-publication.mjs  the GitHub Workflow push with the checkout's own credentials
//   src/prepared-merge.mjs         whether a prepared merge from an earlier attempt may be reused
#pragma once

#include "cli/context.hpp"
#include "merge/github_port.hpp"

#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace revisor::merge {

/** git(cwd, args): trimmed stdout (worker::git by default). */
using LocalGit = std::function<std::string(const std::string& cwd, const std::vector<std::string>& args)>;
LocalGit default_local_git();

/** listRemoteReleaseTags({ repository, rootPath, token, env, runRemoteGit }). */
std::vector<std::string> list_remote_release_tags(const std::string& repository, const std::string& root_path,
                                                  const std::string& token, const cli::Env& env,
                                                  const RemoteGit& remote_git);
/** listLocalReleaseTags(rootPath, baseRef). */
std::vector<std::string> list_local_release_tags(const std::string& root_path, const std::string& base_ref);

/** refs/revisor/prepared/<sha256(String(localPrId))>. */
std::string prepared_ref(const Json& local_pr_id);
void remember_prepared_merge(const std::string& root_path, const Json& local_pr_id, const std::string& merge_commit_sha);
/** Never throws: a stale private ref is harmless. */
void forget_prepared_merge(const std::string& root_path, const Json& local_pr_id, const std::string& merge_commit_sha);
/** forgetPreparedReleaseTag(rootPath, tag, mergeCommitSha). Throws RevisorError. */
void forget_prepared_release_tag(const std::string& root_path, const std::string& tag, const std::string& merge_commit_sha);
/** findPreparedMerge(rootPath, localPrId): { mergeCommitSha, tag } or null. */
Json find_prepared_merge(const std::string& root_path, const Json& local_pr_id);
/** createLocalReleaseTag: true when this call made the tag. Throws RevisorError. */
bool create_local_release_tag(const std::string& root_path, const std::string& merge_commit_sha, const std::string& tag,
                              const std::string& message);

struct PushRequest {
    std::string repository;
    std::string root_path;
    std::string base_ref;
    std::string expected_base_sha;
    std::string merge_commit_sha;
    std::optional<std::string> tag;
    std::string token;
    cli::Env env = cli::Env::current();
    LocalGit run_git = default_local_git();
    RemoteGit remote_git = default_remote_git();
};
/** pushPublishedCommit: fast-forward GitHub's base (and push the tag); BaseMovedError when GitHub moved. */
void push_published_commit(const PushRequest& request);
/** pushReleaseAtomically: TypeError without a tag. */
void push_release_atomically(const PushRequest& request);

// ---- GitHub Workflow ----

/** runPlainGit({ cwd, args, env }): git with prompts off and the push guard opened. */
using PlainGit = std::function<std::string(const std::string& cwd, const std::vector<std::string>& args,
                                           const cli::Env& env)>;
PlainGit default_plain_git();
/** resolvePublishRemoteUrl({ repository, registeredRootPath }). */
std::string resolve_publish_remote_url(const std::string& repository, const std::optional<std::string>& registered_root,
                                       const LocalGit& run_git);

struct PlainPushRequest {
    std::string repository;
    std::string root_path;
    std::optional<std::string> registered_root_path;
    std::string base_ref;
    std::string merge_commit_sha;
    std::optional<std::string> tag;
    cli::Env env = cli::Env::current();
    LocalGit run_git = default_local_git();
    PlainGit run_push = default_plain_git();
};
/** pushWithLocalCredentials: { remoteUrl, refspecs }. */
Json push_with_local_credentials(const PlainPushRequest& request);

// ---- prepared merges ----

/** readPublishedBaseSha({ repository, baseRef, env }): GitHub's base SHA, or null when it has none. */
using ReadPublishedBase = std::function<Json(const Json& repository, const std::string& base_ref, const cli::Env& env)>;
ReadPublishedBase default_read_published_base(CreateGitHubClient create_client = default_create_github_client(),
                                              RemoteGit remote_git = default_remote_git());

/** classifyPreparedMerge: { action: reuse|rebuild, reason, preparedBaseSha, publishedBaseSha, notice }. */
Json classify_prepared_merge(const Json& repository, const Json& pull_request, const Json& prepared,
                             const std::string& base_sha, const cli::Env& env,
                             const ReadPublishedBase& read_published_base);

} // namespace revisor::merge
