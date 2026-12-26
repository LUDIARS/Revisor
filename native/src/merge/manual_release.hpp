// Domain: remote-publication
// The manual release (stage 5e):
//   src/manual-release-channel.mjs  where a manual release goes and whether it makes a GitHub Release
//   src/package-version.mjs         package.json follows the released version
//   src/repository-changes.mjs      the commits and merged local PRs since the last release
//   src/manual-release.mjs          publishManualRelease
#pragma once

#include "cli/context.hpp"
#include "merge/git_publication.hpp"
#include "merge/github_port.hpp"
#include "merge/release_publisher.hpp"

#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace revisor::merge {

/**
 * resolveManualReleaseChannel({ repository, env, githubRelease }):
 * { workflow, githubRelease, githubReleaseAvailable }. `github_release` null or discarded means
 * "not given". Throws RevisorError for a GitHub Release on the GitHub Workflow.
 */
Json resolve_manual_release_channel(const Json& repository, const cli::Env& env, const Json* github_release);

/** syncPackageVersion({ rootPath, version }): { synced, from?, to?, reason? }. */
Json sync_package_version(const std::string& root_path, const std::string& version);

/** The release tags of a checkout (listLocalReleaseTags by default). */
using ListTags = std::function<std::vector<std::string>(const std::string& root_path, const std::string& base_ref)>;

/**
 * collectRepositoryChanges({ repository, from, to, store, runGit, listTags }):
 * { from, to, commits, pullRequests, markdown, notice }.
 */
Json collect_repository_changes(const Json& repository, const std::optional<std::string>& from,
                                const std::optional<std::string>& to, const Json& pull_requests,
                                const ListTags& list_tags = list_local_release_tags);

struct ManualReleaseRequest {
    Json repository;
    std::string kind;
    std::string expected_version;
    std::string title;
    std::string notes;
    /** true, false, or null / discarded for the workflow's default. */
    Json github_release = Json(Json::value_t::discarded);
    cli::Env env = cli::Env::current();
    CreateGitHubClient create_client = default_create_github_client();
    /** Remote git for the App path: the remote tags and the atomic push. */
    RemoteGit remote_git = default_remote_git();
    /** The GitHub Workflow push (pushWithLocalCredentials). */
    PlainPush plain_push = default_plain_push();
    /** The cwd for the Concordia URL of the default notifyRepositoryEvent. */
    std::string cwd;
    /** notifyRepositoryEvent (default when empty); its failures never fail the release. */
    std::function<void(const Json& event)> notify;
    std::function<std::string()> now;
};

/**
 * publishManualRelease: tag the registered base with the next major or minor version, push it
 * (atomically with the base through the GitHub App, or plainly on the GitHub Workflow), create the
 * GitHub Release when asked, write .revisor-version and notify the repository's release targets.
 * { repository, previousVersion, version, tag, commitSha, workflow, githubRelease, packageVersionSync, releaseUrl }.
 */
Json publish_manual_release(const ManualReleaseRequest& request);

} // namespace revisor::merge
