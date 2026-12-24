// Domain: remote-publication
#include "merge/publish_pending.hpp"

#include "common/js_ops.hpp"
#include "common/js_regex.hpp"
#include "common/js_value.hpp"
#include "worker/local_reporter.hpp"
#include "merge/release_version.hpp"
#include "worker/workspace.hpp"

#include <map>
#include <stdexcept>

namespace revisor::merge {
namespace {

std::string lower(std::string value) {
    for (char& c : value) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return value;
}

std::optional<std::string> read_prepared_tag(const std::string& root, const std::string& merge_commit_sha) {
    const std::string output = worker::git(root, {"tag", "--points-at", merge_commit_sha, "--list", "v*"});
    for (const std::string& tag : js::split_lines(output)) {
        if (is_release_tag(tag)) return tag;
    }
    return std::nullopt;
}

bool path_is_repository(const std::string& root) {
    try {
        return worker::git(root, {"rev-parse", "--is-inside-work-tree"}) == "true";
    } catch (...) {
        return false;
    }
}

// Pending refs are named from a PR-ID digest, so `for-each-ref` order is unrelated to merge order.
// Publishing a descendant first would fail the remote base check while its parent waits in the
// same batch.
Json in_merge_order(const std::string& root, const Json& pending) {
    if (pending.size() < 2) return pending;
    std::map<std::string, std::vector<Json>> by_commit;
    worker::Args args{"rev-list", "--topo-order", "--reverse"};
    for (const Json& candidate : pending) {
        const std::string sha = js::to_string(js::get(&candidate, "mergeCommitSha"));
        by_commit[lower(sha)].push_back(candidate);
        args.push_back(sha);
    }
    Json ordered = Json::array();
    for (const std::string& commit : js::split_lines(worker::git(root, args))) {
        const auto found = by_commit.find(lower(commit));
        if (found == by_commit.end()) continue;
        for (const Json& candidate : found->second) ordered.push_back(candidate);
    }
    return ordered;
}

std::string message_of(const std::exception& error) { return error.what(); }

struct Batch {
    const PublishPendingOptions& options;
    Json pull_requests;
    Json entries = Json::array();

    void publish_repository(const Json& repository) {
        const std::string root = options.resolve_merge_root(repository);
        if (!path_is_repository(root)) return;
        const Json pending = list_pending_publishes(root);
        if (pending.empty()) return;
        const std::string name = lower(js::to_string(js::get(&repository, "repository")));
        // The ref name is a digest of the local PR id, so match the records by deriving it again.
        std::map<std::string, Json> by_ref;
        for (const Json& pull_request : pull_requests) {
            if (lower(js::to_string(js::get(&pull_request, "repository"))) != name) continue;
            by_ref[pending_publish_ref(pull_request.contains("id") ? pull_request["id"] : Json())] = pull_request;
        }
        for (const Json& candidate : in_merge_order(root, pending)) {
            const std::string ref = js::to_string(js::get(&candidate, "ref"));
            const std::string merge_commit_sha = js::to_string(js::get(&candidate, "mergeCommitSha"));
            const auto found = by_ref.find(ref);
            const Json* pull_request = found == by_ref.end() ? nullptr : &found->second;
            Json entry{
                {"repository", repository.contains("repository") ? repository["repository"] : Json()},
                {"number", pull_request != nullptr && pull_request->contains("number") ? (*pull_request)["number"] : Json()},
                {"mergeCommitSha", merge_commit_sha},
                {"status", "published"},
                {"reason", nullptr},
            };
            try {
                PublishRequest request;
                request.repository = repository;
                request.repository["registeredRootPath"] =
                    repository.contains("rootPath") ? repository["rootPath"] : Json();
                request.repository["rootPath"] = root;
                // A ref without a record can still be published; the base comes from the registration.
                request.pull_request = pull_request != nullptr
                    ? *pull_request
                    : Json{{"id", nullptr}, {"baseRef", repository.contains("baseRef") ? repository["baseRef"] : Json()}};
                request.expected_base_sha = worker::git(root, {"rev-parse", merge_commit_sha + "^"});
                request.merge_commit_sha = merge_commit_sha;
                request.prepared_tag = read_prepared_tag(root, merge_commit_sha);
                request.env = options.env;
                const Json publication = options.publish(request);
                if (js::to_string(js::get(&publication, "publication")) == kPublicationDeferred) {
                    const Json* reason = js::get(&publication, "deferredReason");
                    entry["status"] = "skipped";
                    entry["reason"] = js::nullish(reason) ? Json("GitHub is still unreachable.") : *reason;
                    entries.push_back(entry);
                    continue;
                }
                try {
                    delete_pending_publish_ref(root, ref, merge_commit_sha);
                } catch (const std::exception& error) {
                    // The push itself went through, and the next run drops the ref (push and Release
                    // are idempotent), so this is not reported as a failure.
                    entry["reason"] = "published, but the pending ref remains: " + message_of(error);
                }
                if (pull_request != nullptr) {
                    const Json* tag = js::get(&publication, "releaseTag");
                    const Json* url = js::get(&publication, "releaseUrl");
                    const Json* recorded_tag = js::get(pull_request, "releaseTag");
                    options.store.update_pull_request(
                        (*pull_request)["id"],
                        Json{{"publication", kPublicationPublished},
                             {"deferredPublishReason", nullptr},
                             {"releaseTag", !js::nullish(tag) ? *tag : !js::nullish(recorded_tag) ? *recorded_tag : Json()},
                             {"releaseUrl", !js::nullish(url) ? *url : Json()},
                             {"publishedAt", options.now ? options.now() : worker::iso_now()}});
                }
            } catch (const std::exception& error) {
                entry["status"] = "failed";
                entry["reason"] = message_of(error);
            }
            entries.push_back(entry);
        }
    }
};

} // namespace

Json publish_pending_publications(const PublishPendingOptions& options) {
    if (!options.store.list_repositories || !options.store.list_pull_requests || !options.store.update_pull_request) {
        throw js::ThrownError("TypeError", "Publishing pending merges requires a state store.");
    }
    Json repositories = Json::array();
    for (const Json& candidate : options.store.list_repositories()) {
        if (!options.repository || lower(js::to_string(js::get(&candidate, "repository"))) == lower(*options.repository)) {
            repositories.push_back(candidate);
        }
    }
    Batch batch{options, options.store.list_pull_requests()};
    const auto run = [&]() -> Json {
        for (const Json& repository : repositories) batch.publish_repository(repository);
        return Json();
    };
    // The same serialization as the path that moves the base ref: a pending push racing a merge would
    // move GitHub's base under it and fail its divergence check.
    if (options.coordinator != nullptr) options.coordinator->run(run);
    else run();
    int published = 0, skipped = 0, failed = 0;
    for (const Json& entry : batch.entries) {
        const std::string status = entry["status"].get<std::string>();
        if (status == "published") ++published;
        else if (status == "skipped") ++skipped;
        else if (status == "failed") ++failed;
    }
    return Json{{"pending", batch.entries.size()},
                {"published", published},
                {"skipped", skipped},
                {"failed", failed},
                {"entries", batch.entries}};
}

} // namespace revisor::merge
