// Domain: remote-publication
#include "merge/base_reconcile.hpp"

#include "cli/config_store.hpp"
#include "cli/file_lock.hpp"
#include "cli/github_access.hpp"
#include "cli/service_log.hpp"
#include "common/js_ops.hpp"
#include "common/node_path.hpp"
#include "merge/merge_errors.hpp"
#include "worker/workspace.hpp"

#include <ostream>

namespace revisor::merge {

namespace {

std::string ascii_lower(std::string text) {
    for (char& c : text) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return text;
}

Json action(const std::string& name, const std::string& local_sha, const std::string& remote_sha) {
    Json out = Json::object();
    out["action"] = name;
    out["localSha"] = local_sha;
    out["remoteSha"] = remote_sha;
    return out;
}

} // namespace

Json reconcile_base_with_remote(const Json& repository, const std::string& base_ref, const ReconcileOptions& options) {
    const std::string root_path = js::to_string(js::get(&repository, "rootPath"));
    const Json* name = js::get(&repository, "repository");
    const std::shared_ptr<GitHubClient> client = options.create_client(options.env);
    const std::string token = client->installation_token(js::to_string(name));
    // FETCH_HEAD is shared by every Git operation here: fetch into a private per-attempt ref.
    const std::string fetched_ref = "refs/revisor/reconcile/" + cli::new_random_uuid();
    std::string remote_sha;
    {
        struct Cleanup {
            const std::string& root;
            const std::string& ref;
            ~Cleanup() {
                try {
                    worker::git(root, {"update-ref", "-d", ref});
                } catch (...) {
                    // A failed fetch may not have created the private ref.
                }
            }
        } cleanup{root_path, fetched_ref};
        options.remote_git(root_path,
                           {"fetch", cli::github_remote_url(name), "+refs/heads/" + base_ref + ":" + fetched_ref}, token,
                           options.env, true);
        remote_sha = worker::git(root_path, {"rev-parse", "--verify", fetched_ref});
    }
    const std::string local_sha = worker::git(root_path, {"rev-parse", "--verify", "refs/heads/" + base_ref});

    if (ascii_lower(remote_sha) == ascii_lower(local_sha) || worker::is_ancestor(root_path, remote_sha, local_sha))
        return action("none", local_sha, remote_sha);
    if (worker::is_ancestor(root_path, local_sha, remote_sha)) {
        worker::advance_local_branch(root_path, base_ref, local_sha, remote_sha);
        return action("fast_forward", remote_sha, remote_sha);
    }
    if (options.fast_forward_only) return action("diverged", local_sha, remote_sha);

    // Both sides have their own commits: a merge commit in a throwaway worktree, kept only when clean.
    const std::string root = worker::make_scratch_dir("revisor-base-reconcile-", cli::config::read_settings(options.env));
    worker::Worktrees worktrees;
    worktrees.root = root;
    worktrees.head = node_path::join({root, "reconcile"});
    worktrees.base = node_path::join({root, "unused"});
    struct Cleanup {
        const std::string& root;
        const worker::Worktrees& worktrees;
        ~Cleanup() { worker::cleanup_worktrees(root, worktrees); }
    } cleanup{root_path, worktrees};
    worker::git_without_lfs(root_path, {"worktree", "add", "--detach", worktrees.head, local_sha});
    try {
        worker::git_without_lfs(worktrees.head, {"-c", "user.name=LUDIARS Revisor", "-c", "user.email=revisor@localhost",
                                                 "merge", "--no-ff", remote_sha, "-m",
                                                 "Reconcile GitHub '" + base_ref + "' into local '" + base_ref + "'"});
    } catch (const std::exception&) {
        throw_revisor_error("GitHub '" + base_ref + "' and local '" + base_ref
                            + "' conflict; reconcile them manually before publishing.");
    }
    const std::string merge_sha = worker::git(worktrees.head, {"rev-parse", "HEAD"});
    worker::advance_local_branch(root_path, base_ref, local_sha, merge_sha);
    return action("merge", merge_sha, remote_sha);
}

MergeLog service_merge_log(const cli::Env& env, std::ostream& err) {
    return [env, &err](const std::string& event, const Json& detail, const std::string& level) {
        cli::service_log(env, err, event, detail, level);
    };
}

Json refresh_review_base(const Json& repository, const std::string& base_ref, const ReconcileOptions& options,
                         const MergeLog& log,
                         const std::function<Json(const Json&, const std::string&, const ReconcileOptions&)>& reconcile) {
    const Json* name = js::get(&repository, "repository");
    try {
        ReconcileOptions fast_forward = options;
        fast_forward.fast_forward_only = true;
        Json result = reconcile(repository, base_ref, fast_forward);
        if (!js::equals(js::get(&result, "action"), "none")) {
            Json detail = Json::object();
            if (name != nullptr) detail["repository"] = *name;
            detail["baseRef"] = base_ref;
            for (const char* key : {"action", "localSha", "remoteSha"})
                if (const Json* value = js::get(&result, key)) detail[key] = *value;
            log("review_base_refreshed", detail, js::equals(js::get(&result, "action"), "diverged") ? "warn" : "info");
        }
        return result;
    } catch (const std::exception& error) {
        Json detail = Json::object();
        if (name != nullptr) detail["repository"] = *name;
        detail["baseRef"] = base_ref;
        detail["reason"] = error.what();
        log("review_base_refresh_failed", detail, "warn");
        Json out = Json::object();
        out["action"] = "unavailable";
        return out;
    }
}

} // namespace revisor::merge
