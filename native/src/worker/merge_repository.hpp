// Domain: local-workspace
// Revisor's persistent merge repository (stage 5e): src/merge-repository.mjs.
//
// Each registered repository gets an independent clone under `<state dir>/merge-repositories`
// (or REVISOR_MERGE_REPOSITORIES_ROOT, which the CLI copies from the mergeRepositoriesRoot setting).
// Only Git metadata and objects are read from the registered checkout; its worktree, refs, index
// and hooks are never changed. The clone's base fast-forwards when the checkout's base moved ahead.
#pragma once

#include "lapilli/json.hpp"

#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace revisor::worker {

using lapilli::Json;

/** git(cwd, args, timeoutMs): trimmed stdout; throws as workspace git does. */
using MergeGit = std::function<std::string(const std::string& cwd, const std::vector<std::string>& args, int timeout_ms)>;
/** The workspace git (two-minute default, longer where Node passes one). */
MergeGit default_merge_git();

/** resolveMergeRepositoriesRoot(statePath, process.env). */
std::string resolve_merge_repositories_root(const std::string& state_path);

/** resolveMergeRepositoryPath({ repository, statePath }). */
std::string resolve_merge_repository_path(const Json& repository, const Json* state_path);

/** catchUpMergeBaseFromSource: { status: advanced|already|source_behind|diverged, mergeBaseSha, sourceBaseSha }. */
Json catch_up_merge_base_from_source(const std::string& merge_root, const std::string& source_root,
                                     const std::string& base_ref, const std::vector<std::string>& source_directories,
                                     const MergeGit& run_git);

/** prepareMergeRepository({ repository, pullRequest, statePath }): { ...repository, registeredRootPath, rootPath }. */
Json prepare_merge_repository(const Json& repository, const Json& pull_request, const std::string& state_path,
                              const MergeGit& run_git);

/** readBaseDivergence({ repository, baseRef }): { diverged, mergeBaseSha, registeredBaseSha }, or null. */
Json read_base_divergence(const Json& repository, const std::string& base_ref, const MergeGit& run_git);

/** advanceMergeBaseAfterBootstrap: { status: advanced|already|no-merge-repository|not-in-step, mergeBaseSha? }. */
Json advance_merge_base_after_bootstrap(const Json& repository, const std::string& state_path,
                                        const std::string& base_ref, const std::string& parent_sha,
                                        const std::string& bootstrap_sha, const MergeGit& run_git);

/** What recoverMergeIndexLock needs of the process: the Structor call. */
struct IndexLockRecovery {
    /** env.LOCALAPPDATA etc. (the whole environment; only the Structor names are passed on). */
    std::vector<std::pair<std::string, std::string>> env;
    /** process.platform == "win32". */
    bool windows = false;
    /** runProcess({ command, args, cwd, env, timeoutMs }) → { ok, stdout, stderr }. */
    std::function<Json(const std::string& command, const std::vector<std::string>& args, const std::string& cwd,
                       const std::vector<std::pair<std::string, std::string>>& env)>
        execute;
};
/** recoverMergeIndexLock(repository, { env, platform, execute }): whether a stale index.lock was cleared. */
bool recover_merge_index_lock(const Json& repository, const IndexLockRecovery& options);

} // namespace revisor::worker
