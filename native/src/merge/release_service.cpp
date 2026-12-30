// Domain: remote-publication
#include "merge/release_service.hpp"

#include "common/js_ops.hpp"
#include "common/js_value.hpp"
#include "merge/release_publisher.hpp"
#include "merge/release_version.hpp"
#include "worker/merge_repository.hpp"

#include <optional>

namespace revisor::merge {
namespace {

std::string string_or_empty(const Json& object, const char* key) {
    const Json* value = js::get(&object, key);
    return js::nullish(value) ? std::string() : js::to_string(value);
}

/** nextVersions(state): the next tags without "v", or nulls when the version is not ready. */
std::pair<Json, Json> next_versions(const Json& state, bool with_prefix) {
    if (js::to_string(js::get(&state, "status")) != "ready") return {Json(nullptr), Json(nullptr)};
    const std::string version = js::to_string(js::get(&state, "version"));
    std::string major = next_manual_release_tag(version, "major");
    std::string minor = next_manual_release_tag(version, "minor");
    if (!with_prefix) {
        major = major.substr(1);
        minor = minor.substr(1);
    }
    return {Json(major), Json(minor)};
}

} // namespace

ReleaseService::ReleaseService(ReleaseServiceOptions options) : options_(std::move(options)) {
    if (!options_.list_repositories || !options_.get_repository || options_.coordinator == nullptr) {
        throw js::ThrownError("TypeError", "Release service requires a store and publication coordinator.");
    }
    if (!options_.initialize_version) {
        options_.initialize_version = [](const std::string& root, const std::string& base_ref, const std::string& version,
                                         const BootstrapCommitted& on_bootstrap) {
            return initialize_local_version(root, base_ref, version, on_bootstrap);
        };
    }
    if (!options_.advance_merge_base) {
        options_.advance_merge_base = [](const Json& repository, const std::string& state_path, const std::string& base_ref,
                                         const std::string& parent, const std::string& bootstrap) {
            return worker::advance_merge_base_after_bootstrap(repository, state_path, base_ref, parent, bootstrap,
                                                              worker::default_merge_git());
        };
    }
}

Json ReleaseService::release_channel(const Json& repository) {
    const Json channel = resolve_manual_release_channel(repository, options_.env, nullptr);
    return Json{{"workflow", channel["workflow"]}, {"githubReleaseAvailable", channel["githubReleaseAvailable"]}};
}

Json ReleaseService::repository(const std::string& name) {
    Json repository = options_.get_repository(name);
    if (repository.is_discarded() || repository.is_null() || !js::truthy(&repository)) {
        throw js::ThrownError("Error", "Repository '" + name + "' is not registered.");
    }
    return repository;
}

Json ReleaseService::list_projects() {
    Json out = Json::array();
    for (const Json& repository : options_.list_repositories()) {
        const Json version = inspect_local_version_state(string_or_empty(repository, "rootPath"));
        const auto [major, minor] = next_versions(version, false);
        const Json channel = release_channel(repository);
        Json project = Json::object();
        for (const char* key : {"repository", "rootPath", "baseRef"}) {
            const Json* value = js::get(&repository, key);
            if (value != nullptr && !value->is_discarded()) project[key] = *value;
        }
        project["version"] = version;
        project["nextMajor"] = major;
        project["nextMinor"] = minor;
        project["workflow"] = channel["workflow"];
        project["githubReleaseAvailable"] = channel["githubReleaseAvailable"];
        out.push_back(project);
    }
    return out;
}

Json ReleaseService::initialize(const std::string& name, const Json& version) {
    const Json repo = repository(name);
    return options_.coordinator->run([&]() -> Json {
        // The bootstrap commit lands on the registered base; the merge repository's base follows it
        // in the same coordinator, so no merge moves that base meanwhile.
        std::optional<Json> merge_base;
        const std::string root = string_or_empty(repo, "rootPath");
        const std::string base_ref = string_or_empty(repo, "baseRef");
        const std::string registered = options_.initialize_version(
            root, base_ref, js::to_string(&version), [&](const std::string& parent, const std::string& bootstrap) {
                merge_base = options_.advance_merge_base(repo, options_.state_path, base_ref, parent, bootstrap);
            });
        Json out = Json::object();
        const Json* repo_name = js::get(&repo, "repository");
        if (repo_name != nullptr && !repo_name->is_discarded()) out["repository"] = *repo_name;
        out["version"] = registered;
        if (merge_base && js::truthy(&*merge_base)) out["mergeBase"] = *merge_base;
        return out;
    });
}

Json ReleaseService::release(const std::string& name, const Json& request) {
    const Json repo = repository(name);
    ManualReleaseRequest publish;
    publish.repository = repo;
    publish.kind = string_or_empty(request, "kind");
    publish.expected_version = string_or_empty(request, "expectedVersion");
    publish.title = string_or_empty(request, "title");
    publish.notes = string_or_empty(request, "notes");
    const Json* github_release = js::get(&request, "githubRelease");
    if (github_release != nullptr) publish.github_release = *github_release;
    publish.env = options_.env;
    publish.cwd = options_.cwd;
    return options_.coordinator->run([&]() -> Json { return options_.publish(publish); });
}

Json ReleaseService::release_state(const std::string& name) {
    const Json repo = repository(name);
    const std::string root = string_or_empty(repo, "rootPath");
    const Json version = inspect_local_version_state(root);
    const std::optional<std::string> latest = latest_release_tag(options_.list_tags(root, string_or_empty(repo, "baseRef")));
    const Json pull_requests = options_.list_pull_requests ? options_.list_pull_requests() : Json::array();
    const Json changes = collect_repository_changes(repo, std::nullopt, std::nullopt, pull_requests, options_.list_tags);
    const auto [major, minor] = next_versions(version, true);
    const Json channel = release_channel(repo);
    Json out = Json::object();
    for (const char* key : {"repository", "id"}) {
        const Json* value = js::get(&repo, key);
        if (value != nullptr && !value->is_discarded()) out[key] = *value;
    }
    out["version"] = version;
    out["latestReleaseTag"] = latest ? Json(*latest) : Json(nullptr);
    out["nextMajor"] = major;
    out["nextMinor"] = minor;
    out["unreleasedCommitCount"] = changes["commits"].size();
    out["workflow"] = channel["workflow"];
    out["githubReleaseAvailable"] = channel["githubReleaseAvailable"];
    return out;
}

} // namespace revisor::merge
