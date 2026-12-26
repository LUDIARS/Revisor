// Domain: remote-publication
// src/release-service.mjs: the release API behind /v1/repositories/:name/release* and the UI's
// release page (list, initialize .revisor-version, publish, read the release state).
#pragma once

#include "merge/manual_release.hpp"
#include "merge/publication_records.hpp"

#include <functional>
#include <string>

namespace revisor::merge {

struct ReleaseServiceOptions {
    /** store.listRepositories(). */
    std::function<Json()> list_repositories;
    /** store.getRepository(name): the repository, or null / discarded when none is registered. */
    std::function<Json(const std::string& name)> get_repository;
    /** store.listPullRequests() (collectRepositoryChanges). */
    std::function<Json()> list_pull_requests;
    /** store.path: the state DB the merge repository sits beside. */
    std::string state_path;
    PublicationCoordinator* coordinator = nullptr;
    cli::Env env = cli::Env::current();
    std::string cwd;
    /** publishManualRelease; the request arrives with the repository and env filled in. */
    std::function<Json(const ManualReleaseRequest&)> publish = publish_manual_release;
    /** initializeLocalVersion. */
    std::function<std::string(const std::string& root, const std::string& base_ref, const std::string& version,
                              const BootstrapCommitted& on_bootstrap)>
        initialize_version;
    /** advanceMergeBaseAfterBootstrap({ repository, statePath, baseRef, parentSha, bootstrapSha }). */
    std::function<Json(const Json& repository, const std::string& state_path, const std::string& base_ref,
                       const std::string& parent_sha, const std::string& bootstrap_sha)>
        advance_merge_base;
    ListTags list_tags = list_local_release_tags;
};

class ReleaseService {
public:
    /** TypeError without a store or a coordinator. */
    explicit ReleaseService(ReleaseServiceOptions options);

    Json list_projects();
    /** { repository, version, mergeBase? } */
    Json initialize(const std::string& name, const Json& version);
    /** request: { kind, expectedVersion, title, notes, githubRelease? } (validateManualRelease). */
    Json release(const std::string& name, const Json& request);
    Json release_state(const std::string& name);

private:
    Json repository(const std::string& name);
    Json release_channel(const Json& repository);

    ReleaseServiceOptions options_;
};

} // namespace revisor::merge
