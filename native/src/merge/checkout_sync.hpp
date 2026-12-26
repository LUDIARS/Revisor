// Domain: local-workspace
// The registered checkout after a merge (stage 5e):
//   src/source-checkout-sync.mjs  fast-forward the checkout's base to the merge result when it is safe
//   src/checkout-sync.mjs         judge (and only judge) whether the merge reached the checkout's base
#pragma once

#include "lapilli/json.hpp"

#include <string>

namespace revisor::merge {

using lapilli::Json;

/** syncSourceCheckout({ sourceRootPath, mergeRootPath, baseRef }): { synced, reason } or { synced, from, to }. */
Json sync_source_checkout(const Json* source_root_path, const Json* merge_root_path, const Json* base_ref);

/** describeCheckoutSync(state). */
std::string describe_checkout_sync(const std::string& state);
/** inspectCheckoutSync({ repoPath, baseRef, mergeCommitSha }): { state, detail, baseSha }. */
Json inspect_checkout_sync(const std::string& repo_path, const std::string& base_ref, const Json& merge_commit_sha);
/** sanitizeCheckoutSyncDetail(value): `value` is the error message or the text. */
std::string sanitize_checkout_sync_detail(const std::string& text);

} // namespace revisor::merge
