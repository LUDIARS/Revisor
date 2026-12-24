// Domain: remote-publication
// Publishing a local squash merge (stage 5e):
//   src/local-version.mjs                .revisor-version in the registered checkout
//   src/release-preparation.mjs          tag selection, Release Notes, the leak gate, the local tag
//   src/deferred-publication.mjs         the local end state when GitHub is out of reach
//   src/github-workflow-publication.mjs  the plain push of the GitHub Workflow
//   src/release-publisher.mjs            the Revisor Workflow: push, Release, version write-back
#pragma once

#include "cli/context.hpp"
#include "merge/git_publication.hpp"
#include "merge/github_port.hpp"

#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace revisor::merge {

// ---- .revisor-version ----

/** inspectLocalVersionState(rootPath): { status, version, managed, error? }; never throws. */
Json inspect_local_version_state(const std::string& root_path);
/** prepareRegisteredVersionFile(rootPath). Throws RevisorError for an invalid file. */
Json prepare_registered_version_file(const std::string& root_path);
/** Called after the bootstrap commit lands on the registered base. */
using BootstrapCommitted = std::function<void(const std::string& parent_sha, const std::string& bootstrap_sha)>;
/** initializeLocalVersion(rootPath, baseRef, initialVersion, { onBootstrapCommitted }): the version written. */
std::string initialize_local_version(const std::string& root_path, const std::string& base_ref,
                                     const std::string& initial_version, const BootstrapCommitted& on_bootstrap = {});
/** assertLocalVersionUnchanged(rootPath, baseSha, headSha). Throws RevisorError. */
void assert_local_version_unchanged(const std::string& root_path, const std::string& base_sha, const std::string& head_sha);
/** assertLocalVersionUnchangedAgainstRegisteredBase(repository, { baseRef, headRef }). */
void assert_local_version_unchanged_against_registered_base(const Json& repository, const std::string& base_ref,
                                                            const std::string& head_ref);

// ---- release preparation ----

struct PreparedRelease {
    std::optional<std::string> tag;
    std::string release_notes;
};
/** prepareRelease({ repository, mergeCommitSha, preparedTag, localVersion, releasedTags }). */
PreparedRelease prepare_release(const Json& repository, const std::string& merge_commit_sha,
                                const std::optional<std::string>& prepared_tag, const std::string& local_version,
                                const std::vector<std::string>& released_tags);

/** publishWithoutGitHub: the deferred publication record. */
Json publish_without_github(const Json& repository, const Json& pull_request, const std::string& merge_commit_sha,
                            const std::optional<std::string>& prepared_tag, const std::string& local_version,
                            const std::string& reason);

/** push for the GitHub Workflow (pushWithLocalCredentials by default). */
using PlainPush = std::function<void(const PlainPushRequest& request)>;
PlainPush default_plain_push();

/** publishWithGitHubWorkflow: a failed push becomes a deferred publication. */
Json publish_with_github_workflow(const Json& repository, const Json& pull_request, const std::string& merge_commit_sha,
                                  const std::optional<std::string>& prepared_tag, const std::string& local_version,
                                  const cli::Env& env, const PlainPush& push);

struct PublishRequest {
    Json repository;
    Json pull_request;
    std::string expected_base_sha;
    std::string merge_commit_sha;
    std::optional<std::string> prepared_tag;
    bool defer_push = false;
    cli::Env env = cli::Env::current();
    CreateGitHubClient create_client = default_create_github_client();
    RemoteGit remote_git = default_remote_git();
    PlainPush plain_push = default_plain_push();
};
/** publishMergedPullRequest: { mergeCommitSha, releaseTag, releaseUrl, publication, deferredReason? }. */
Json publish_merged_pull_request(const PublishRequest& request);

} // namespace revisor::merge
