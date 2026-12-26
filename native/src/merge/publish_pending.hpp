// Domain: remote-publication
// Publishing the merges that were deferred while GitHub was out of reach (stage 5e):
//   src/publish-pending.mjs  `revisor publish-pending` / POST /v1/publish-pending
//
// The deferred path already left the local repository in the end state of a normal merge, so what
// is left is the push and the Release. Each pending ref is published again with the normal
// publication; a success drops the ref and marks the record published, and a GitHub that is still
// out of reach is a skip, not a failure (spec/plan/deferred-publish-design.md §1.3).
#pragma once

#include "merge/publication_records.hpp"
#include "merge/release_publisher.hpp"

#include <functional>
#include <optional>
#include <string>

namespace revisor::merge {

/** The state store calls the batch uses. */
struct PendingPublishStore {
    std::function<Json()> list_repositories;
    std::function<Json()> list_pull_requests;
    std::function<void(const Json& id, const Json& patch)> update_pull_request;
};

struct PublishPendingOptions {
    PendingPublishStore store;
    /** Only this repository (case-insensitive), or every registered repository. */
    std::optional<std::string> repository;
    cli::Env env = cli::Env::current();
    std::function<Json(const PublishRequest& request)> publish = publish_merged_pull_request;
    /** The Revisor-owned merge repository of a registered repository. */
    std::function<std::string(const Json& repository)> resolve_merge_root;
    /** The publication lock shared with the merge path; null runs without it. */
    PublicationCoordinator* coordinator = nullptr;
    std::function<std::string()> now;
};

/** publishPendingPublications: { pending, published, skipped, failed, entries }. */
Json publish_pending_publications(const PublishPendingOptions& options);

} // namespace revisor::merge
