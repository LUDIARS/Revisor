// Domain: local-workspace
// src/workspace.mjs, src/scratch-space.mjs, src/review-diff.mjs, src/worktree-mutation-lock.mjs and
// commitAndAdvanceAutofix of src/runner.mjs: the disposable review worktrees and the local branch moves.
// Failures throw WorkspaceError with the Node message (and the git exit status where Node keeps it).
#pragma once

#include "lapilli/json.hpp"

#include <functional>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

namespace revisor::worker {

using Json = lapilli::Json;
using Args = std::vector<std::string>;

class WorkspaceError : public std::runtime_error {
public:
    explicit WorkspaceError(const std::string& message, std::optional<int> exit_code = std::nullopt,
                            std::string name = "Error", std::string code = {})
        : std::runtime_error(message), exit_code_(exit_code), name_(std::move(name)), code_(std::move(code)) {}
    [[nodiscard]] std::optional<int> exit_code() const noexcept { return exit_code_; }
    /** The JS error class Node throws (Error, TypeError, RevisorError). */
    [[nodiscard]] const std::string& name() const noexcept { return name_; }
    /** One of common/failure_code.hpp, or empty. */
    [[nodiscard]] const std::string& code() const noexcept { return code_; }

private:
    std::optional<int> exit_code_;
    std::string name_;
    std::string code_;
};

/** git(cwd, args, timeoutMs): trimmed stdout, or WorkspaceError("git <sub> failed: ...", exitCode). */
std::string git(const std::string& cwd, const Args& args, int timeout_ms = 120'000);
/** gitWithoutLfs: the same with the LFS filters switched off. */
std::string git_without_lfs(const std::string& cwd, const Args& args, int timeout_ms = 120'000);
/** NO_LFS_FILTER_ARGS: the `-c` pairs that switch the LFS filter off for one git call. */
const Args& no_lfs_filter_args();

void assert_safe_ref(const std::string& value, const std::string& label);
void assert_safe_sha(const Json& value, const std::string& label);

/** resolveScratchRoot(settings): settings.reviewScratchRoot (absolute) or the OS temp directory. */
std::string resolve_scratch_root(const Json& settings);
/** makeScratchDir(prefix, settings): mkdtemp under the scratch root (created when missing). */
std::string make_scratch_dir(const std::string& prefix, const Json& settings);

std::string tracked_changes(const std::string& worktree_path);
std::optional<std::string> branch_worktree(const std::string& repo_path, const std::string& ref);
bool is_ancestor(const std::string& repo_path, const std::string& ancestor, const std::string& descendant);

/** resolveReviewDiffOrigin: { headSha, baseSha, mergeBase }. */
Json resolve_review_diff_origin(const std::string& source_repo_path, const std::string& base_repo_path,
                                const std::string& head_ref, const std::string& base_ref);
Json inspect_local_pull_request(const std::string& repo_path, const std::string& head_ref, const std::string& base_ref);

struct Worktrees {
    std::string root;
    std::string head;
    std::string base;
    std::string merge_base;
    /** "sparse" when the registration chose review_checkout sparse; empty otherwise (no key in Node). */
    std::string checkout;
};

/** prepareLocalWorktrees(request, settings): two detached worktrees under a new scratch directory. */
Worktrees prepare_local_worktrees(const Json& request, const Json& settings);
/** cleanupWorktrees(repoPath, worktrees): best effort, never throws. */
void cleanup_worktrees(const std::string& repo_path, const Worktrees& worktrees);

std::string diff_patch_id(const std::string& repo_path, const Json& sha, const Json& base_sha);

inline constexpr const char* kAutofixTrailer = "Revisor-Autofix: true";
bool revisor_autofix_only(const std::string& repo_path, const Json& expected_sha, const Json& current_sha);
std::string advance_local_branch(const std::string& repo_path, const std::string& ref, std::string expected_sha,
                                 const std::string& next_sha);

/** commitAndAdvanceAutofix(cwd, repoPath, request): the reviewed head SHA. */
std::string commit_and_advance_autofix(const std::string& cwd, const std::string& repo_path, const Json& request);

// src/review-diff.mjs
std::string read_unified_diff(const std::string& cwd, const std::string& merge_base);
std::vector<std::string> read_changed_paths(const std::string& cwd, const std::string& merge_base);
std::vector<std::string> parse_gitlink_paths(const std::string& raw_diff);
std::vector<std::string> read_gitlink_paths(const std::string& cwd, const std::string& merge_base);
/** readChangeProfile: { unifiedDiff, changedPaths, classification }. */
Json read_change_profile(const std::string& cwd, const std::string& merge_base);

/** withWorktreeMutationLock(repositoryPath, operation): one Git worktree mutation per repository at a time. */
void with_worktree_mutation_lock(const std::string& repository_path, const std::function<void()>& operation);

} // namespace revisor::worker
