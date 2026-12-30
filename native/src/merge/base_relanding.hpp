// Domain: remote-publication
// Landing a head's net change on the current base (stage 5e):
//   src/base-relanding.mjs  relandHeadOnBase, the unmerged paths and the conflict message
//   src/submit-probe.mjs    the same landing at submission, only to see whether it would conflict
#pragma once

#include "lapilli/json.hpp"

#include <string>
#include <vector>

namespace revisor::merge {

using lapilli::Json;

/** conflictedPaths(worktreePath): the unmerged paths, each once, in index order ([] when unreadable). */
std::vector<std::string> conflicted_paths(const std::string& worktree_path);
/** conflictMessage(baseRef, paths). */
std::string conflict_message(const std::string& base_ref, const std::vector<std::string>& paths);
/**
 * relandHeadOnBase: a detached worktree at `base_sha` with `head_sha` squash-merged and left staged.
 * Throws MergeConflictError when the head does not land. Returns { worktreePath, baseSha, headSha }.
 * With checkout "sparse" (the registration's review_checkout) the worktree writes out only the files the head
 * changed since the merge base and the repository root; the squash result is the same as a full checkout.
 */
Json reland_head_on_base(const std::string& repo_path, const std::string& worktree_path, const Json& base_sha,
                         const Json& head_sha, const std::string& base_ref, const std::string& checkout = "full");

/** probeBaseMergeability({ mergeRepository, baseRef, headSha }): { status: clean|conflict|unknown, ... }. */
Json probe_base_mergeability(const Json& merge_repository, const std::string& base_ref, const Json& head_sha);

} // namespace revisor::merge
