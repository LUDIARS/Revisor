#include "tools/merge_runner.hpp"

#include "common/js_value.hpp"
#include "common/node_path.hpp"
#include "cli/context.hpp"
#include "cli/config_store.hpp"
#include "cli/github_access.hpp"
#include "merge/base_reconcile.hpp"
#include "merge/base_relanding.hpp"
#include "merge/checkout_sync.hpp"
#include "merge/merge_errors.hpp"
#include "merge/publication_records.hpp"
#include "worker/merge_repository.hpp"
#include "worker/workspace.hpp"

#include "lapilli/fs.hpp"
#include "lapilli/json.hpp"

#include <filesystem>
#include <iostream>
#include <sstream>
#include <string>

namespace revisor::tools {
namespace {

using lapilli::Json;

void send(const Json& message) {
    std::cout << lapilli::json::stringify(message) << "\n";
    std::cout.flush();
}

std::string str(const Json& args, std::size_t index) {
    if (index >= args.size() || !args[index].is_string()) return "";
    return args[index].get<std::string>();
}

const Json& at(const Json& args, std::size_t index) {
    static const Json null_value;
    return index < args.size() ? args[index] : null_value;
}

std::string field(const Json& object, const char* key) {
    return object.is_object() && object.contains(key) && object[key].is_string() ? object[key].get<std::string>() : "";
}

std::vector<std::string> strings(const Json& value) {
    std::vector<std::string> out;
    if (value.is_array())
        for (const Json& item : value) out.push_back(item.is_string() ? item.get<std::string>() : "");
    return out;
}


Json strings_json(const std::vector<std::string>& values) {
    Json out = Json::array();
    for (const auto& value : values) out.push_back(value);
    return out;
}

const Json* member(const Json& object, const char* key) {
    return object.is_object() && object.contains(key) ? &object[key] : nullptr;
}

/** An error as the parity script describes it: { name, message, stack } or { thrown: "text" }. */
merge::FailureText failure_of(const Json& spec) {
    merge::FailureText failure;
    if (spec.is_object() && spec.contains("thrown")) {
        failure.is_error = false;
        failure.message = spec["thrown"].get<std::string>();
        return failure;
    }
    failure.name = spec.value("name", std::string("Error"));
    failure.message = spec.value("message", std::string());
    if (spec.contains("stack") && spec["stack"].is_string()) failure.stack = spec["stack"].get<std::string>();
    return failure;
}

cli::Env env_of(const Json& value) {
    lapilli::process::EnvList list;
    if (value.is_object())
        for (const auto& [key, item] : value.items())
            if (item.is_string()) list.emplace_back(key, item.get<std::string>());
    return cli::Env(std::move(list));
}

/** A GitHub stand-in: { token, tokenError, tokenErrorStatus, github } (github: a local repository path). */
class FakeGitHub final : public merge::GitHubClient {
public:
    explicit FakeGitHub(Json spec) : spec_(std::move(spec)) {}
    std::string installation_token(const std::string& repository) override {
        if (spec_.contains("tokenError")) {
            const int status = spec_.value("tokenErrorStatus", 0);
            if (status != 0) throw cli::GitHubApiError(spec_["tokenError"].get<std::string>(), status, "/repos/" + repository + "/installation");
            throw cli::CliError(spec_["tokenError"].get<std::string>());
        }
        return spec_.value("token", std::string("token-for-tests"));
    }
    Json release_by_tag(const std::string&, const std::string&) override { return Json(nullptr); }
    Json create_release(const std::string&, const Json& release) override { return release; }

private:
    Json spec_;
};

merge::ReconcileOptions reconcile_options(const Json& options, Json& remote_calls) {
    merge::ReconcileOptions out;
    out.fast_forward_only = options.value("fastForwardOnly", false);
    out.env = env_of(options.value("env", Json::object()));
    const Json fake = options.value("fake", Json::object());
    out.create_client = [fake](const cli::Env& env) -> std::shared_ptr<merge::GitHubClient> {
        // Node calls createClient(readGitHubAppCredentials(env)): the credentials are read first.
        cli::config::read_github_app_credentials(env);
        return std::make_shared<FakeGitHub>(fake);
    };
    out.remote_git = [fake, &remote_calls](const std::string& cwd, const std::vector<std::string>& args,
                                           const std::string& token, const cli::Env&, bool authorized) {
        Json call = Json::object();
        call["args"] = strings_json(args);
        call["token"] = token;
        call["authorizedPublication"] = authorized;
        remote_calls.push_back(call);
        std::vector<std::string> local = args;
        if (local.size() > 1) local[1] = fake.value("github", std::string());
        return worker::git(cwd, local);
    };
    return out;
}

/** recoverMergeIndexLock with a canned Structor: { platform, env, response, removeLock }. */
Json recover_index_lock(const Json& repository, const Json& options) {
    worker::IndexLockRecovery recovery;
    recovery.windows = field(options, "platform") == "win32";
    if (options.contains("env") && options["env"].is_object())
        for (const auto& [key, value] : options["env"].items())
            if (value.is_string()) recovery.env.emplace_back(key, value.get<std::string>());
    Json calls = Json::array();
    const Json response = options.value("response", Json::object());
    const bool remove_lock = options.value("removeLock", false);
    recovery.execute = [&](const std::string& command, const std::vector<std::string>& args, const std::string& cwd,
                           const std::vector<std::pair<std::string, std::string>>& env) {
        Json call = Json::object();
        call["command"] = command;
        call["args"] = Json::array();
        for (const auto& arg : args) call["args"].push_back(arg);
        call["cwd"] = cwd;
        Json names = Json::array();
        for (const auto& entry : env) names.push_back(entry.first);
        call["env"] = names;
        calls.push_back(call);
        if (remove_lock) {
            std::error_code error;
            std::filesystem::remove(lapilli::fs::from_utf8(node_path::join({cwd, ".git", "index.lock"})), error);
        }
        return response;
    };
    Json out = Json::object();
    out["recovered"] = worker::recover_merge_index_lock(repository, recovery);
    out["calls"] = calls;
    return out;
}

Json call(const std::string& name, const Json& args) {
    using namespace worker;
    const MergeGit run_git = default_merge_git();
    if (name == "resolveMergeRepositoryPath") {
        const Json& options = at(args, 0);
        const Json* state_path = options.is_object() && options.contains("statePath") ? &options["statePath"] : nullptr;
        return resolve_merge_repository_path(options.value("repository", Json::object()), state_path);
    }
    if (name == "catchUpMergeBaseFromSource") {
        const Json& options = at(args, 0);
        return catch_up_merge_base_from_source(field(options, "mergeRoot"), field(options, "sourceRoot"),
                                               field(options, "baseRef"), strings(options.value("sourceDirectories", Json::array())),
                                               run_git);
    }
    if (name == "prepareMergeRepository") {
        const Json& options = at(args, 0);
        return prepare_merge_repository(options.value("repository", Json(nullptr)),
                                        options.value("pullRequest", Json(nullptr)), field(options, "statePath"), run_git);
    }
    if (name == "readBaseDivergence") {
        const Json& options = at(args, 0);
        return read_base_divergence(options.value("repository", Json(nullptr)), field(options, "baseRef"), run_git);
    }
    if (name == "advanceMergeBaseAfterBootstrap") {
        const Json& options = at(args, 0);
        return advance_merge_base_after_bootstrap(options.value("repository", Json(nullptr)), field(options, "statePath"),
                                                  field(options, "baseRef"), field(options, "parentSha"),
                                                  field(options, "bootstrapSha"), run_git);
    }
    if (name == "recoverMergeIndexLock") return recover_index_lock(at(args, 0), at(args, 1));
    if (name == "isDeferredPublication") return merge::is_deferred_publication(&at(args, 0));
    if (name == "pendingPublishRef") return merge::pending_publish_ref(at(args, 0));
    if (name == "rememberPendingPublish") {
        merge::remember_pending_publish(str(args, 0), at(args, 1), str(args, 2));
        return Json(nullptr);
    }
    if (name == "forgetPendingPublish") {
        merge::forget_pending_publish(str(args, 0), at(args, 1), str(args, 2));
        return Json(nullptr);
    }
    if (name == "deletePendingPublishRef") {
        merge::delete_pending_publish_ref(str(args, 0), str(args, 1), str(args, 2));
        return Json(nullptr);
    }
    if (name == "listPendingPublishes") return merge::list_pending_publishes(str(args, 0));
    if (name == "mergeFailureMessage") return merge::merge_failure_message(failure_of(at(args, 0)));
    if (name == "writeMergeFailureLog") {
        const Json& options = at(args, 0);
        std::ostringstream stream;
        Json out = Json::object();
        out["record"] = merge::write_merge_failure_log(
            failure_of(options.value("error", Json::object())), options.value("repository", Json::object()),
            options.value("pullRequest", Json::object()), options.value("mergeRootPath", Json(nullptr)),
            options.value("now", std::string()), stream);
        out["written"] = stream.str();
        return out;
    }
    if (name == "previousReviewSnapshot") return merge::previous_review_snapshot(&at(args, 0));
    if (name == "reviewRestartMessage") return merge::review_restart_message(at(args, 0), str(args, 1));
    if (name == "notifyReviewRestart") {
        const Json& options = at(args, 0);
        Json sent = Json::array();
        Json out = Json::object();
        out["result"] = merge::notify_review_restart(member(options, "pullRequest"), options.value("reason", std::string()),
                                                     member(options, "baseUrl"), [&sent](const Json& message) {
                                                         sent.push_back(message);
                                                         return Json(true);
                                                     });
        out["sent"] = sent;
        return out;
    }
    if (name == "syncSourceCheckout") {
        const Json& options = at(args, 0);
        return merge::sync_source_checkout(member(options, "sourceRootPath"), member(options, "mergeRootPath"),
                                           member(options, "baseRef"));
    }
    if (name == "describeCheckoutSync") return merge::describe_checkout_sync(str(args, 0));
    if (name == "sanitizeCheckoutSyncDetail") return merge::sanitize_checkout_sync_detail(str(args, 0));
    if (name == "inspectCheckoutSync") {
        const Json& options = at(args, 0);
        return merge::inspect_checkout_sync(field(options, "repoPath"), field(options, "baseRef"),
                                            options.value("mergeCommitSha", Json(nullptr)));
    }
    if (name == "conflictedPaths") return strings_json(merge::conflicted_paths(str(args, 0)));
    if (name == "conflictMessage") return merge::conflict_message(str(args, 0), strings(at(args, 1)));
    if (name == "relandHeadOnBase") {
        const Json& options = at(args, 0);
        return merge::reland_head_on_base(field(options, "repoPath"), field(options, "worktreePath"),
                                          options.value("baseSha", Json(nullptr)), options.value("headSha", Json(nullptr)),
                                          field(options, "baseRef"));
    }
    if (name == "probeBaseMergeability") {
        const Json& options = at(args, 0);
        return merge::probe_base_mergeability(options.value("mergeRepository", Json::object()), field(options, "baseRef"),
                                              options.value("headSha", Json(nullptr)));
    }
    if (name == "reconcileBaseWithRemote") {
        const Json& options = at(args, 0);
        Json remote_calls = Json::array();
        Json out = Json::object();
        out["result"] = merge::reconcile_base_with_remote(options.value("repository", Json::object()),
                                                          field(options, "baseRef"), reconcile_options(options, remote_calls));
        out["remoteCalls"] = remote_calls;
        return out;
    }
    if (name == "refreshReviewBase") {
        const Json& options = at(args, 0);
        Json remote_calls = Json::array();
        Json logs = Json::array();
        Json out = Json::object();
        out["result"] = merge::refresh_review_base(
            options.value("repository", Json::object()), field(options, "baseRef"), reconcile_options(options, remote_calls),
            [&logs](const std::string& event, const Json& detail, const std::string& level) {
                Json entry = Json::array({event, detail, level});
                logs.push_back(entry);
            });
        out["logs"] = logs;
        out["remoteCalls"] = remote_calls;
        return out;
    }
    throw std::runtime_error("unknown call " + name);
}

} // namespace

int run_merge_protocol() {
    std::string line;
    while (std::getline(std::cin, line)) {
        if (line.empty()) continue;
        const Json message = Json::parse(line);
        Json answer = Json::object();
        Json failure = Json::object();
        try {
            answer["value"] = call(message.value("call", std::string()), message.value("args", Json::array()));
        } catch (const merge::MergeConflictError& error) {
            failure["name"] = error.name();
            failure["message"] = error.what();
            failure["conflictedPaths"] = strings_json(error.conflicted_paths());
        } catch (const worker::WorkspaceError& error) {
            failure["name"] = error.name();
            failure["message"] = error.what();
            if (error.exit_code()) failure["exitCode"] = *error.exit_code();
        } catch (const js::ThrownError& error) {
            failure["name"] = error.name();
            failure["message"] = error.what();
        } catch (const cli::CliError& error) {
            failure["name"] = "RevisorError";
            failure["message"] = error.what();
        } catch (const std::exception& error) {
            failure["name"] = "Error";
            failure["message"] = error.what();
        }
        if (!failure.empty()) answer["error"] = std::move(failure);
        send(answer);
    }
    return 0;
}

} // namespace revisor::tools
