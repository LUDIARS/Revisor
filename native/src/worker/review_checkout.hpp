// Domain: local-workspace
// How a review worktree is written out (the registration's `review_checkout`): src/review-checkout.mjs.
//
// - `full` (the default): every file is checked out, as before.
// - `sparse`: only the files the diff touches and the files at the repository root are written; the rest
//   stay in the index as skip-worktree, so git status / diff / commit look as they would after a full
//   checkout. `git sparse-checkout` is not used, because in a worktree it writes
//   `extensions.worktreeConfig` into the registered checkout's config.
#pragma once

#include "lapilli/json.hpp"

#include <optional>
#include <string>
#include <vector>

namespace revisor::worker {

using lapilli::Json;

/** validateReviewCheckout(value): undefined/null → nullopt; "full"/"sparse"; anything else throws Error. */
std::optional<std::string> validate_review_checkout(const Json* value);

/** reviewCheckoutMode(repository): "sparse" or "full" (old registrations without the field are full). */
std::string review_checkout_mode(const Json& repository);

/** sparseReviewPaths(repoPath, mergeBase, headSha): changed paths and root files of head, sorted, unique. */
std::vector<std::string> sparse_review_paths(const std::string& repo_path, const std::string& merge_base,
                                             const std::string& head_sha);

/** addSparseWorktree({ repoPath, worktreePath, sha, keepPaths, configArgs }). */
void add_sparse_worktree(const std::string& repo_path, const std::string& worktree_path, const std::string& sha,
                         const std::vector<std::string>& keep_paths, const std::vector<std::string>& config_args = {});

} // namespace revisor::worker
