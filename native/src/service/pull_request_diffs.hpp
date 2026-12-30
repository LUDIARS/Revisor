// Domain: review-plan
// src/pull-request-diff-service.mjs: the changed files of one submitted local PR and the diff of one of
// them, always between the PR's stored SHAs, so the operator sees the bytes Revisor reviews.
#pragma once

#include "lapilli/json.hpp"

#include <functional>
#include <list>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace revisor::service {

using Json = lapilli::Json;

struct PullRequestDiffsOptions {
    /** localPrService.getPullRequest(id): the PR, or null. */
    std::function<Json(const Json& id)> get_pull_request;
    /** localPrService.getRepository(name): the registered repository, or null. */
    std::function<Json(const Json& repository)> get_repository;
    /** git(cwd, args): trimmed stdout; worker::git when empty. */
    std::function<std::string(const std::string& cwd, const std::vector<std::string>& args)> run_git;
};

/** parseChangedFiles(output): `git diff --name-status -z` as [{ status, path, previousPath }]. */
Json parse_changed_files(const std::string& output);

/**
 * PullRequestDiffService. Failures throw js::ThrownError or worker::WorkspaceError with the Node text.
 * Thread-safety: thread-safe; git runs outside the lock of the listing cache.
 */
class PullRequestDiffs {
public:
    explicit PullRequestDiffs(PullRequestDiffsOptions options);

    /** { pullRequestId, baseSha, headSha, files } */
    Json files(const Json& id);
    /** { pullRequestId, file, diff }; `path` must be one of files(id). */
    Json file_diff(const Json& id, const Json& path);

private:
    struct Context {
        Json pull_request;
        std::string root_path;
    };
    Context context(const Json& id) const;
    Json files_of(const Context& context);

    PullRequestDiffsOptions options_;
    std::mutex mutex_;
    /** The newest listings, oldest first. */
    std::list<std::pair<std::string, Json>> listings_;
};

} // namespace revisor::service
