// Domain: remote-publication
#include "merge/git_publication.hpp"

#include "cli/github_access.hpp"
#include "common/js_ops.hpp"
#include "common/js_regex.hpp"
#include "common/js_string.hpp"
#include "common/js_value.hpp"
#include "merge/merge_errors.hpp"
#include "merge/release_version.hpp"
#include "worker/process.hpp"
#include "worker/workspace.hpp"

#include "lapilli/crypto.hpp"

#include <algorithm>
#include <map>

namespace revisor::merge {

namespace {

std::string lower(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return value;
}

/** line.split(/\s+/, 2). */
std::vector<std::string> split_whitespace_two(const std::string& line) {
    static const js::JsRegex kSpaces("\\s+", "g");
    std::vector<std::string> parts;
    const std::wstring units = js::to_units(line);
    std::size_t start = 0;
    for (const js::RegexMatch& match : kSpaces.match_all(line)) {
        if (parts.size() == 2) break;
        if (match.end == match.index) continue;
        parts.push_back(js::from_units(std::wstring_view(units).substr(start, match.index - start)));
        start = match.end;
    }
    if (parts.size() < 2) parts.push_back(js::from_units(std::wstring_view(units).substr(start)));
    return parts;
}

std::vector<std::string> non_empty_lines(const std::string& output) {
    std::vector<std::string> lines;
    for (std::string& line : js::split_lines(output)) {
        if (!line.empty()) lines.push_back(std::move(line));
    }
    return lines;
}

/** refsByName(output): the last line for a ref wins, as Map#set does. */
std::map<std::string, std::string> refs_by_name(const std::string& output) {
    std::map<std::string, std::string> refs;
    for (const std::string& line : non_empty_lines(output)) {
        const auto parts = split_whitespace_two(line);
        refs[parts.size() > 1 ? parts[1] : std::string("undefined")] = parts[0];
    }
    return refs;
}

std::vector<std::string> push_args(const std::string& url, const std::vector<std::string>& refspecs) {
    std::vector<std::string> args = {"push"};
    if (refspecs.size() > 1) args.emplace_back("--atomic");
    args.push_back(url);
    args.insert(args.end(), refspecs.begin(), refspecs.end());
    return args;
}

bool same_sha(const std::optional<std::string>& left, const std::optional<std::string>& right) {
    return left && right && !left->empty() && !right->empty() && lower(*left) == lower(*right);
}

} // namespace

LocalGit default_local_git() {
    return [](const std::string& cwd, const std::vector<std::string>& args) { return worker::git(cwd, args); };
}

std::vector<std::string> list_remote_release_tags(const std::string& repository, const std::string& root_path,
                                                  const std::string& token, const cli::Env& env,
                                                  const RemoteGit& remote_git) {
    const Json name = repository;
    const std::string output = remote_git(
        root_path, {"ls-remote", "--tags", "--refs", cli::github_remote_url(&name), "refs/tags/v*"}, token, env, true);
    std::vector<std::string> tags;
    for (const std::string& line : non_empty_lines(output)) {
        const auto parts = split_whitespace_two(line);
        if (parts.size() < 2) continue;  // undefined?.replace(...) is filtered out
        std::string tag = parts[1];
        if (tag.rfind("refs/tags/", 0) == 0) tag = tag.substr(10);
        if (is_release_tag(tag)) tags.push_back(tag);
    }
    return tags;
}

std::vector<std::string> list_local_release_tags(const std::string& root_path, const std::string& base_ref) {
    const std::string output = worker::git(root_path, {"tag", "--merged", "refs/heads/" + base_ref, "--list", "v*"});
    std::vector<std::string> tags;
    for (const std::string& line : js::split_lines(output)) {
        if (is_release_tag(line)) tags.push_back(line);
    }
    return tags;
}

std::string prepared_ref(const Json& local_pr_id) {
    return "refs/revisor/prepared/" + lapilli::crypto::sha256_hex(js::to_string(&local_pr_id));
}

void remember_prepared_merge(const std::string& root_path, const Json& local_pr_id, const std::string& merge_commit_sha) {
    worker::git(root_path, {"update-ref", prepared_ref(local_pr_id), merge_commit_sha});
}

void forget_prepared_merge(const std::string& root_path, const Json& local_pr_id, const std::string& merge_commit_sha) {
    try {
        worker::git(root_path, {"update-ref", "-d", prepared_ref(local_pr_id), merge_commit_sha});
    } catch (const std::exception&) {
        // Publication has already succeeded and the base now reaches the commit.
    }
}

void forget_prepared_release_tag(const std::string& root_path, const std::string& tag, const std::string& merge_commit_sha) {
    if (!is_release_tag(tag)) throw_revisor_error("Prepared release tag '" + tag + "' is not canonical.");
    const std::string target = worker::git(root_path, {"rev-list", "-n", "1", tag});
    if (lower(target) != lower(merge_commit_sha)) {
        throw_revisor_error("Prepared release tag '" + tag + "' points to another commit.");
    }
    worker::git(root_path, {"tag", "-d", tag});
}

Json find_prepared_merge(const std::string& root_path, const Json& local_pr_id) {
    std::string merge_commit_sha;
    try {
        merge_commit_sha = worker::git(root_path, {"rev-parse", "--verify", prepared_ref(local_pr_id)});
    } catch (const std::exception&) {
        // Compatibility with tagged preparations made before private recovery refs.
        merge_commit_sha = worker::git(root_path, {"log", "--all", "--fixed-strings",
                                                   "--grep=Revisor-Local-PR: " + js::to_string(&local_pr_id),
                                                   "--format=%H", "-1"});
    }
    if (merge_commit_sha.empty()) return Json();
    std::vector<std::string> tags;
    for (const std::string& line :
         js::split_lines(worker::git(root_path, {"tag", "--points-at", merge_commit_sha, "--list", "v*"}))) {
        if (is_release_tag(line)) tags.push_back(line);
    }
    if (tags.size() > 1) {
        throw_revisor_error("Prepared merge '" + js::to_string(&local_pr_id) + "' has multiple release tags.");
    }
    Json out = Json::object();
    out["mergeCommitSha"] = merge_commit_sha;
    out["tag"] = tags.empty() ? Json() : Json(tags[0]);
    return out;
}

bool create_local_release_tag(const std::string& root_path, const std::string& merge_commit_sha, const std::string& tag,
                              const std::string& message) {
    if (!worker::git(root_path, {"tag", "--list", tag}).empty()) {
        const std::string target = worker::git(root_path, {"rev-list", "-n", "1", tag});
        if (lower(target) == lower(merge_commit_sha)) return false;
        throw_revisor_error("Release tag '" + tag + "' already points to another commit.");
    }
    worker::git(root_path, {"-c", "user.name=LUDIARS Revisor", "-c", "user.email=revisor@localhost", "tag", "-a", tag,
                            merge_commit_sha, "-m", message});
    return true;
}

void push_published_commit(const PushRequest& request) {
    const Json name = request.repository;
    const std::string url = cli::github_remote_url(&name);
    std::vector<std::string> args = {"ls-remote", url, "refs/heads/" + request.base_ref};
    if (request.tag) {
        args.push_back("refs/tags/" + *request.tag);
        args.push_back("refs/tags/" + *request.tag + "^{}");
    }
    const auto refs = refs_by_name(request.remote_git(request.root_path, args, request.token, request.env, true));
    const auto lookup = [&](const std::string& ref) -> std::optional<std::string> {
        const auto found = refs.find(ref);
        if (found == refs.end()) return std::nullopt;
        return found->second;
    };
    const std::optional<std::string> remote_base = lookup("refs/heads/" + request.base_ref);
    std::optional<std::string> remote_tag;
    if (request.tag) {
        remote_tag = lookup("refs/tags/" + *request.tag + "^{}");
        if (!remote_tag) remote_tag = lookup("refs/tags/" + *request.tag);
    }
    const auto push = [&](const std::vector<std::string>& refspecs) {
        try {
            request.remote_git(request.root_path, push_args(url, refspecs), request.token, request.env, true);
        } catch (const WorkspaceError& error) {
            throw WorkspaceError(error.what(), error.exit_code(), error.name(), failure_code::push_rejected);
        }
    };
    // An empty SHA in the listing reads as missing, as `?? null` keeps "" but `!remote.baseSha` rejects it.
    if (!remote_base || remote_base->empty()) {
        const std::string all = request.remote_git(request.root_path, {"ls-remote", url}, request.token, request.env, true);
        if (!js::trim(all).empty()) throw_revisor_error("GitHub branch '" + request.base_ref + "' does not exist.");
        std::vector<std::string> initial = {request.merge_commit_sha + ":refs/heads/" + request.base_ref};
        if (request.tag) initial.push_back("refs/tags/" + *request.tag + ":refs/tags/" + *request.tag);
        push(initial);
        return;
    }
    bool remote_contains = lower(*remote_base) == lower(request.merge_commit_sha);
    if (!remote_contains) {
        std::string merge_base;
        try {
            merge_base = request.run_git(request.root_path, {"merge-base", *remote_base, request.merge_commit_sha});
        } catch (const std::exception&) {
            throw_revisor_error("GitHub '" + request.base_ref + "' is not contained in the local source of truth.");
        }
        remote_contains = lower(merge_base) == lower(request.merge_commit_sha);
    }
    if (!remote_contains) {
        std::string merge_base;
        try {
            merge_base = request.run_git(request.root_path, {"merge-base", *remote_base, request.expected_base_sha});
        } catch (const std::exception&) {
            throw_revisor_error("GitHub '" + request.base_ref + "' is not contained in the local source of truth.");
        }
        if (lower(merge_base) != lower(*remote_base)) {
            throw BaseMovedError("GitHub '" + request.base_ref + "' moved independently; reconcile it with local '"
                                 + request.base_ref + "' before publishing.");
        }
    }
    if (request.tag && remote_tag && !remote_tag->empty() && lower(*remote_tag) != lower(request.merge_commit_sha)) {
        throw_revisor_error("GitHub release tag '" + *request.tag + "' points to another commit.");
    }
    std::vector<std::string> refspecs;
    if (!remote_contains) refspecs.push_back(request.merge_commit_sha + ":refs/heads/" + request.base_ref);
    if (request.tag && (!remote_tag || remote_tag->empty())) {
        refspecs.push_back("refs/tags/" + *request.tag + ":refs/tags/" + *request.tag);
    }
    if (refspecs.empty()) return;
    push(refspecs);
}

void push_release_atomically(const PushRequest& request) {
    if (!request.tag || request.tag->empty()) js::throw_type_error("Atomic Release publication requires a tag.");
    push_published_commit(request);
}

// ---- GitHub Workflow ----

PlainGit default_plain_git() {
    return [](const std::string& cwd, const std::vector<std::string>& args, const cli::Env& env) {
        worker::EnvList child;
        for (const auto& entry : env.list()) {
            if (entry.first == "GIT_TERMINAL_PROMPT" || entry.first == "REVISOR_PUBLISHING"
                || entry.first == "ALLOW_MAIN_PUSH") {
                continue;
            }
            child.push_back(entry);
        }
        // A credential prompt would hang the publish: fail instead and defer it.
        child.emplace_back("GIT_TERMINAL_PROMPT", "0");
        child.emplace_back("REVISOR_PUBLISHING", "1");
        child.emplace_back("ALLOW_MAIN_PUSH", "1");
        worker::ProcessRequest process;
        process.command = "git";
        process.args = args;
        process.cwd = cwd;
        process.env = child;
        process.timeout = std::chrono::milliseconds(120'000);
        const worker::ProcessResult result = worker::run_process(process);
        if (!result.ok) {
            const std::string err = js::trim(result.stderr_text);
            throw_revisor_error("git " + (args.empty() ? std::string("undefined") : args[0]) + " failed: "
                                + (err.empty() ? js::trim(result.stdout_text) : err));
        }
        return js::trim(result.stdout_text);
    };
}

std::string resolve_publish_remote_url(const std::string& repository, const std::optional<std::string>& registered_root,
                                       const LocalGit& run_git) {
    const Json name = repository;
    if (registered_root && !registered_root->empty()) {
        std::string url;
        try {
            url = run_git(*registered_root, {"remote", "get-url", "origin"});
        } catch (const std::exception&) {
            return cli::github_remote_url(&name);
        }
        if (!url.empty()) return cli::assert_github_publish_remote_url(url, repository);
    }
    return cli::github_remote_url(&name);
}

Json push_with_local_credentials(const PlainPushRequest& request) {
    const std::string remote_url =
        resolve_publish_remote_url(request.repository, request.registered_root_path, request.run_git);
    std::vector<std::string> refspecs = {request.merge_commit_sha + ":refs/heads/" + request.base_ref};
    if (request.tag) refspecs.push_back("refs/tags/" + *request.tag + ":refs/tags/" + *request.tag);
    request.run_push(request.root_path, push_args(remote_url, refspecs), request.env);
    Json out = Json::object();
    out["remoteUrl"] = remote_url;
    out["refspecs"] = refspecs;
    return out;
}

// ---- prepared merges ----

ReadPublishedBase default_read_published_base(CreateGitHubClient create_client, RemoteGit remote_git) {
    return [create_client = std::move(create_client), remote_git = std::move(remote_git)](
               const Json& repository, const std::string& base_ref, const cli::Env& env) -> Json {
        const auto client = create_client(env);
        const Json* name = js::get(&repository, "repository");
        const std::string token = client->installation_token(js::to_string(name));
        const std::string root = js::to_string(js::get(&repository, "rootPath"));
        const std::string output = remote_git(root, {"ls-remote", cli::github_remote_url(name), "refs/heads/" + base_ref},
                                              token, env, true);
        const std::vector<std::string> lines = non_empty_lines(output);
        if (lines.empty()) return Json();
        static const js::JsRegex kRemoteSha(R"(^([0-9a-f]{40,64})\s+(\S+)$)", "i");
        for (const std::string& line : lines) {
            const auto match = kRemoteSha.exec(js::trim(line));
            if (match && match->groups[2] == std::optional<std::string>("refs/heads/" + base_ref)) return *match->groups[1];
        }
        throw_revisor_error("GitHub returned an unreadable listing for '" + base_ref + "'.");
    };
}

namespace {

std::optional<std::string> parent_of_prepared_merge(const std::string& root, const std::string& merge_commit_sha) {
    try {
        return worker::git(root, {"rev-parse", merge_commit_sha + "^"});
    } catch (const std::exception&) {
        return std::nullopt;
    }
}

bool is_commit_present(const std::string& root, const std::string& sha) {
    try {
        worker::git(root, {"cat-file", "-e", sha + "^{commit}"});
        return true;
    } catch (const std::exception&) {
        return false;
    }
}

std::string containment(const std::string& root, const std::optional<std::string>& container,
                        const std::string& merge_commit_sha) {
    if (!container || container->empty()) return "absent";
    if (same_sha(container, merge_commit_sha)) return "contains";
    if (!is_commit_present(root, *container)) return "unknown";
    try {
        worker::git(root, {"merge-base", "--is-ancestor", merge_commit_sha, *container});
        return "contains";
    } catch (const std::exception&) {
        return "excludes";
    }
}

Json optional_json(const std::optional<std::string>& value) { return value ? Json(*value) : Json(); }

} // namespace

Json classify_prepared_merge(const Json& repository, const Json& pull_request, const Json& prepared,
                             const std::string& base_sha, const cli::Env& env,
                             const ReadPublishedBase& read_published_base) {
    const std::string root = js::to_string(js::get(&repository, "rootPath"));
    const std::string merge_sha = js::to_string(js::get(&prepared, "mergeCommitSha"));
    const std::string id = js::to_string(js::get(&pull_request, "id"));
    const std::string base_ref = js::to_string(js::get(&pull_request, "baseRef"));
    const std::optional<std::string> prepared_base = parent_of_prepared_merge(root, merge_sha);
    const std::string prepared_label = prepared_base ? *prepared_base : "an unknown base";
    const auto result = [&](const char* action, const char* reason, const Json& published, const Json& notice) {
        Json out = Json::object();
        out["action"] = action;
        out["reason"] = reason;
        out["preparedBaseSha"] = optional_json(prepared_base);
        out["publishedBaseSha"] = published;
        out["notice"] = notice;
        return out;
    };
    if (same_sha(prepared_base, base_sha)) return result("reuse", "current_base", Json(), Json());
    Json published;
    try {
        published = read_published_base(repository, base_ref, env);
    } catch (const std::exception&) {
        // Authentication and transport failures can carry credentials: never interpolate them.
        return result("reuse", "unverified", Json(),
                      "Local PR " + id + ": kept the prepared merge " + merge_sha + " built on " + prepared_label
                          + " even though local '" + base_ref + "' has moved to " + base_sha
                          + "; GitHub could not be read while verifying whether it was already published.");
    }
    const std::optional<std::string> published_sha =
        published.is_string() ? std::optional<std::string>(published.get<std::string>()) : std::nullopt;
    const std::string contained = containment(root, published_sha, merge_sha);
    const std::string published_text = js::to_string(&published);
    if (contained == "contains") {
        return result("reuse", "published", published,
                      "Local PR " + id + ": reused the prepared merge " + merge_sha + " because GitHub '" + base_ref
                          + "' (" + published_text + ") already contains it, while local '" + base_ref + "' is at "
                          + base_sha + ".");
    }
    if (contained == "unknown") {
        return result("reuse", "unverified", published,
                      "Local PR " + id + ": kept the prepared merge " + merge_sha + " built on " + prepared_label
                          + "; GitHub '" + base_ref + "' is at " + published_text
                          + ", which is not present locally, so publication could not be verified. Fetch '" + base_ref
                          + "' and retry.");
    }
    return result("rebuild", "stale", published,
                  "Local PR " + id + ": discarded the stale prepared merge " + merge_sha + " built on " + prepared_label
                      + "; local '" + base_ref + "' has moved to " + base_sha + " and GitHub '" + base_ref + "' ("
                      + (published_sha ? *published_sha : std::string("missing")) + ") does not contain it. Rebuilding the squash merge on "
                      + base_sha + ".");
}

} // namespace revisor::merge
