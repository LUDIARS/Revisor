// Domain: remote-publication
#include "merge/release_publisher.hpp"

#include "cli/github_access.hpp"
#include "cli/local_pr_commands.hpp"
#include "cli/simple_commands.hpp"
#include "common/js_ops.hpp"
#include "common/js_regex.hpp"
#include "common/js_string.hpp"
#include "common/node_path.hpp"
#include "logic/leakage.hpp"
#include "merge/merge_errors.hpp"
#include "merge/release_version.hpp"
#include "worker/workspace.hpp"

#include "lapilli/fs.hpp"

#include <filesystem>
#include <fstream>

namespace revisor::merge {

namespace {

constexpr const char* kVersionFile = ".revisor-version";

std::string version_path(const std::string& root) { return node_path::join({root, kVersionFile}); }

bool is_tracked(const std::string& root) { return worker::git(root, {"ls-files", "--", kVersionFile}) == kVersionFile; }

std::string message_of(const std::exception& error) { return error.what(); }

Json publication(const std::string& merge_commit_sha, const std::optional<std::string>& tag, const Json& release_url,
                 const char* state) {
    Json out = Json::object();
    out["mergeCommitSha"] = merge_commit_sha;
    out["releaseTag"] = tag ? Json(*tag) : Json();
    out["releaseUrl"] = release_url;
    out["publication"] = state;
    return out;
}

std::vector<ReleaseChange> release_changes(const std::string& root, const std::optional<std::string>& previous_tag,
                                           const std::string& merge_commit_sha) {
    const std::string range = (previous_tag ? *previous_tag : std::string("null")) + ".." + merge_commit_sha;
    const std::string output = worker::git(root, {"log", "--format=%H%x09%s", range});
    std::vector<ReleaseChange> changes;
    for (const std::string& line : js::split_lines(output)) {
        if (line.empty()) continue;
        const std::size_t tab = line.find('\t');
        if (tab == std::string::npos) changes.push_back({line, "Untitled change"});
        else changes.push_back({line.substr(0, tab), line.substr(tab + 1)});
    }
    return changes;
}

} // namespace

// ---- .revisor-version ----

Json inspect_local_version_state(const std::string& root_path) {
    Json out = Json::object();
    try {
        if (!is_tracked(root_path)) {
            out["status"] = "missing";
            out["version"] = nullptr;
            out["managed"] = false;
            return out;
        }
        const std::string version = cli::normalize_local_version(cli::read_text_file(version_path(root_path)), true);
        const std::string flag = worker::git(root_path, {"ls-files", "-t", "--", kVersionFile});
        out["status"] = version == "uninitialized" ? "uninitialized" : "ready";
        out["version"] = version;
        out["managed"] = flag.rfind("S ", 0) == 0;
        return out;
    } catch (const std::exception& error) {
        out = Json::object();
        out["status"] = "invalid";
        out["version"] = nullptr;
        out["managed"] = false;
        out["error"] = message_of(error);
        return out;
    }
}

Json prepare_registered_version_file(const std::string& root_path) {
    const Json state = inspect_local_version_state(root_path);
    if (state["status"] == "missing") return state;
    if (state["status"] == "invalid") throw_revisor_error(state["error"].get<std::string>());
    const std::string version = cli::prepare_local_version_file(root_path);
    Json out = Json::object();
    out["status"] = version == "uninitialized" ? "uninitialized" : "ready";
    out["version"] = version;
    out["managed"] = true;
    return out;
}

std::string initialize_local_version(const std::string& root_path, const std::string& base_ref,
                                     const std::string& initial_version, const BootstrapCommitted& on_bootstrap) {
    const std::string version = cli::normalize_local_version(initial_version, false);
    const Json state = inspect_local_version_state(root_path);
    if (state["status"] == "ready") {
        throw_revisor_error("Version is already registered as '" + state["version"].get<std::string>() + "'.");
    }
    if (state["status"] == "invalid") throw_revisor_error(state["error"].get<std::string>());
    if (state["status"] == "uninitialized") return cli::write_local_version(root_path, version);

    const std::string branch = worker::git(root_path, {"symbolic-ref", "--short", "HEAD"});
    if (branch != base_ref) {
        throw_revisor_error("Version bootstrap requires '" + base_ref + "' to be checked out (found '" + branch + "').");
    }
    const std::string path = version_path(root_path);
    std::error_code code;
    if (std::filesystem::exists(lapilli::fs::from_utf8(path), code)) {
        throw_revisor_error(std::string(kVersionFile)
                            + " exists but is not tracked; preserve or remove it before registration.");
    }
    const std::string parent_sha = worker::git(root_path, {"rev-parse", "--verify", "HEAD"});
    bool committed = false;
    try {
        {
            std::ofstream file(lapilli::fs::from_utf8(path), std::ios::binary | std::ios::trunc);
            file << "uninitialized\n";
            if (!file.good()) throw_revisor_error("Cannot write " + path);
        }
        worker::git(root_path, {"add", "--", kVersionFile});
        worker::git(root_path, {"-c", "user.name=LUDIARS Revisor", "-c", "user.email=revisor@localhost", "commit",
                                "--no-verify", "--only", "-m", "chore: bootstrap Revisor version state", "--",
                                kVersionFile});
        committed = true;
    } catch (...) {
        try {
            worker::git(root_path, {"reset", "HEAD", "--", kVersionFile});
        } catch (const std::exception&) {
            // The index may not contain the new path; cleanup remains best-effort.
        }
        std::filesystem::remove(lapilli::fs::from_utf8(path), code);
        throw;
    }
    (void)committed;
    if (on_bootstrap) {
        const std::string bootstrap_sha = worker::git(root_path, {"rev-parse", "--verify", "HEAD"});
        on_bootstrap(parent_sha, bootstrap_sha);
    }
    return cli::write_local_version(root_path, version);
}

void assert_local_version_unchanged(const std::string& root_path, const std::string& base_sha, const std::string& head_sha) {
    static const js::JsRegex kObjectName("^[0-9a-fA-F]{7,64}$");
    if (!kObjectName.test(base_sha) || !kObjectName.test(head_sha)) {
        throw_revisor_error("Version-file comparison requires Git object names.");
    }
    const std::string changed =
        worker::git(root_path, {"diff", "--name-only", base_sha + "..." + head_sha, "--", kVersionFile});
    if (!changed.empty()) {
        throw_revisor_error(std::string(kVersionFile)
                            + " is Revisor-owned local state and cannot be changed by a local PR.");
    }
}

void assert_local_version_unchanged_against_registered_base(const Json& repository, const std::string& base_ref,
                                                            const std::string& head_ref) {
    const std::string root = resolve_version_root_path(repository);
    worker::assert_safe_ref(base_ref, "base_ref");
    worker::assert_safe_ref(head_ref, "head_ref");
    const std::string base_sha = worker::git(root, {"rev-parse", "--verify", "refs/heads/" + base_ref});
    const std::string head_sha = worker::git(root, {"rev-parse", "--verify", "refs/heads/" + head_ref});
    assert_local_version_unchanged(root, base_sha, head_sha);
}

// ---- release preparation ----

PreparedRelease prepare_release(const Json& repository, const std::string& merge_commit_sha,
                                const std::optional<std::string>& prepared_tag, const std::string& local_version,
                                const std::vector<std::string>& released_tags) {
    ReleaseSelection selection = prepared_tag && !prepared_tag->empty() ? ReleaseSelection{prepared_tag, "prepared"}
                                                                        : select_release_tag(released_tags, local_version);
    std::optional<std::string> tag = selection.tag;
    std::vector<std::string> others;
    for (const std::string& candidate : released_tags) {
        if (!tag || candidate != *tag) others.push_back(candidate);
    }
    const std::optional<std::string> previous_tag = latest_release_tag(others);
    const std::string kind = selection.kind == "prepared" ? classify_release_kind(previous_tag, *tag) : selection.kind;
    // A patch tag prepared by an older Revisor is never promoted into a new GitHub Release.
    if (kind == "patch") tag.reset();
    const std::string root = js::to_string(js::get(&repository, "rootPath"));
    std::string notes;
    if (tag) {
        notes = compose_release_notes(js::to_string(js::get(&repository, "repository")), tag, previous_tag, kind,
                                      kind == "initial" ? std::vector<ReleaseChange>{}
                                                        : release_changes(root, previous_tag, merge_commit_sha));
    }
    const Json leakage = logic::scan_text_for_leaks(notes, "release-notes");
    const long long total = leakage["totalFindings"].get<long long>();
    if (total > 0) {
        throw_revisor_error("Release Notes contain " + std::to_string(total)
                            + " potential information leakage finding(s).");
    }
    if (tag) create_local_release_tag(root, merge_commit_sha, *tag, *tag + ": human-selected " + kind + " release");
    return {tag, notes};
}

Json publish_without_github(const Json& repository, const Json& pull_request, const std::string& merge_commit_sha,
                            const std::optional<std::string>& prepared_tag, const std::string& local_version,
                            const std::string& reason) {
    const std::string root = js::to_string(js::get(&repository, "rootPath"));
    const auto released = list_local_release_tags(root, js::to_string(js::get(&pull_request, "baseRef")));
    const PreparedRelease release = prepare_release(repository, merge_commit_sha, prepared_tag, local_version, released);
    Json out = publication(merge_commit_sha, release.tag, Json(), "deferred");
    out["deferredReason"] = reason;
    return out;
}

PlainPush default_plain_push() {
    return [](const PlainPushRequest& request) { push_with_local_credentials(request); };
}

Json publish_with_github_workflow(const Json& repository, const Json& pull_request, const std::string& merge_commit_sha,
                                  const std::optional<std::string>& prepared_tag, const std::string& local_version,
                                  const cli::Env& env, const PlainPush& push) {
    const std::string root = js::to_string(js::get(&repository, "rootPath"));
    const std::string base_ref = js::to_string(js::get(&pull_request, "baseRef"));
    const auto released = list_local_release_tags(root, base_ref);
    const PreparedRelease release = prepare_release(repository, merge_commit_sha, prepared_tag, local_version, released);
    try {
        PlainPushRequest request;
        request.repository = js::to_string(js::get(&repository, "repository"));
        request.root_path = root;
        const Json* registered = js::get(&repository, "registeredRootPath");
        if (!js::nullish(registered)) request.registered_root_path = js::to_string(registered);
        request.base_ref = base_ref;
        request.merge_commit_sha = merge_commit_sha;
        request.tag = release.tag;
        request.env = env;
        push(request);
    } catch (const std::exception& error) {
        Json out = publication(merge_commit_sha, release.tag, Json(), "deferred");
        out["deferredReason"] = "Plain push to GitHub failed: " + message_of(error);
        return out;
    }
    // The version file is written only once the push went out: a deferred publish must re-send the same version.
    if (release.tag) cli::write_local_version(resolve_version_root_path(repository), *release.tag);
    return publication(merge_commit_sha, release.tag, Json(), "published");
}

Json publish_merged_pull_request(const PublishRequest& request) {
    const Json& repository = request.repository;
    const std::string version_root = resolve_version_root_path(repository);
    const std::string local_version = cli::prepare_local_version_file(version_root);
    if (!request.defer_push && cli::resolve_repository_workflow(&repository, request.env) == "github") {
        return publish_with_github_workflow(repository, request.pull_request, request.merge_commit_sha,
                                            request.prepared_tag, local_version, request.env, request.plain_push);
    }
    const std::string name = js::to_string(js::get(&repository, "repository"));
    std::shared_ptr<GitHubClient> client;
    std::string token;
    std::optional<std::string> unreachable;
    if (request.defer_push) {
        unreachable = "--defer-push was requested.";
    } else {
        try {
            client = request.create_client(request.env);
            token = client->installation_token(name);
        } catch (const std::exception& error) {
            if (!cli::is_installation_not_found(error)) throw;
            unreachable = "The GitHub App is not installed for " + name + ".";
        }
    }
    if (unreachable) {
        return publish_without_github(repository, request.pull_request, request.merge_commit_sha, request.prepared_tag,
                                      local_version, *unreachable);
    }
    const std::string root = js::to_string(js::get(&repository, "rootPath"));
    const std::string base_ref = js::to_string(js::get(&request.pull_request, "baseRef"));
    std::vector<std::string> released = list_local_release_tags(root, base_ref);
    for (std::string& tag : list_remote_release_tags(name, root, token, request.env, request.remote_git)) {
        released.push_back(std::move(tag));
    }
    const PreparedRelease release =
        prepare_release(repository, request.merge_commit_sha, request.prepared_tag, local_version, released);
    PushRequest push;
    push.repository = name;
    push.root_path = root;
    push.base_ref = base_ref;
    push.expected_base_sha = request.expected_base_sha;
    push.merge_commit_sha = request.merge_commit_sha;
    push.tag = release.tag;
    push.token = token;
    push.env = request.env;
    push.remote_git = request.remote_git;
    push_published_commit(push);
    if (!release.tag) return publication(request.merge_commit_sha, std::nullopt, Json(), "published");
    Json created = client->release_by_tag(name, *release.tag);
    if (created.is_null()) {
        Json body = Json::object();
        body["tag_name"] = *release.tag;
        body["target_commitish"] = request.merge_commit_sha;
        body["name"] = *release.tag;
        body["body"] = release.release_notes;
        body["draft"] = false;
        body["prerelease"] = false;
        created = client->create_release(name, body);
    }
    // Written back to the same checkout the version was read from.
    cli::write_local_version(version_root, *release.tag);
    const Json* url = js::get(&created, "html_url");
    return publication(request.merge_commit_sha, release.tag, url && url->is_string() ? *url : Json(), "published");
}

} // namespace revisor::merge
