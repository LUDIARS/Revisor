// Domain: native-parity
#include "tools/merge_runner.hpp"

#include "common/js_value.hpp"
#include "common/node_path.hpp"
#include "cli/context.hpp"
#include "cli/config_store.hpp"
#include "cli/github_access.hpp"
#include "common/js_ops.hpp"
#include "merge/base_reconcile.hpp"
#include "merge/base_relanding.hpp"
#include "merge/checkout_sync.hpp"
#include "merge/git_publication.hpp"
#include "merge/local_merge.hpp"
#include "merge/release_publisher.hpp"
#include "merge/publish_pending.hpp"
#include "merge/manual_release.hpp"
#include "merge/release_service.hpp"
#include "merge/release_version.hpp"
#include "merge/merge_errors.hpp"
#include "merge/publication_records.hpp"
#include "worker/merge_repository.hpp"
#include "worker/workspace.hpp"

#include "lapilli/fs.hpp"
#include "lapilli/json.hpp"

#include <filesystem>
#include <iostream>
#include <memory>
#include <optional>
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

// ---- release preparation, publication and the local squash merge ----

std::optional<std::string> optional_string(const Json& object, const char* key) {
    if (!object.is_object() || !object.contains(key) || !object[key].is_string()) return std::nullopt;
    return object[key].get<std::string>();
}

Json optional_json(const std::optional<std::string>& value) { return value ? Json(*value) : Json(nullptr); }

/** A GitHub App client stand-in that records its release calls. */
class FakeReleaseClient final : public merge::GitHubClient {
public:
    FakeReleaseClient(Json spec, std::shared_ptr<Json> calls) : spec_(std::move(spec)), calls_(std::move(calls)) {}
    std::string installation_token(const std::string& repository) override {
        return FakeGitHub(spec_).installation_token(repository);
    }
    Json release_by_tag(const std::string& repository, const std::string& tag) override {
        calls_->push_back(Json::array({"releaseByTag", repository, tag}));
        return spec_.contains("release") ? spec_["release"] : Json(nullptr);
    }
    Json create_release(const std::string& repository, const Json& release) override {
        calls_->push_back(Json::array({"createRelease", repository, release}));
        if (spec_.contains("createError")) throw cli::CliError(spec_["createError"].get<std::string>());
        Json out = Json::object();
        if (spec_.contains("createdUrl")) out["html_url"] = spec_["createdUrl"];
        return out;
    }

private:
    Json spec_;
    std::shared_ptr<Json> calls_;
};

merge::CreateGitHubClient fake_release_client(const Json& fake, std::shared_ptr<Json> calls) {
    return [fake, calls](const cli::Env& env) -> std::shared_ptr<merge::GitHubClient> {
        cli::config::read_github_app_credentials(env);
        return std::make_shared<FakeReleaseClient>(fake, calls);
    };
}

/** git against the local "GitHub": the URL argument (index 1) becomes fake.github. */
merge::RemoteGit fake_remote_git(const Json& fake, std::shared_ptr<Json> calls) {
    return [fake, calls](const std::string& cwd, const std::vector<std::string>& args, const std::string& token,
                         const cli::Env&, bool authorized) {
        Json call = Json::object();
        call["args"] = strings_json(args);
        call["token"] = token;
        call["authorizedPublication"] = authorized;
        calls->push_back(call);
        std::vector<std::string> local = args;
        for (auto& arg : local)
            if (arg.rfind("https://github.com/", 0) == 0) arg = fake.value("github", std::string());
        return worker::git(cwd, local);
    };
}

std::vector<merge::ReleaseChange> changes_of(const Json& value) {
    std::vector<merge::ReleaseChange> out;
    if (value.is_array())
        for (const auto& item : value) out.push_back({item.value("sha", std::string()), item.value("subject", std::string())});
    return out;
}

merge::PushRequest push_request(const Json& options, std::shared_ptr<Json> calls) {
    merge::PushRequest request;
    request.repository = field(options, "repository");
    request.root_path = field(options, "rootPath");
    request.base_ref = field(options, "baseRef");
    request.expected_base_sha = options.value("expectedBaseSha", std::string());
    request.merge_commit_sha = field(options, "mergeCommitSha");
    request.tag = optional_string(options, "tag");
    request.token = options.value("token", std::string());
    request.env = env_of(options.value("env", Json::object()));
    request.remote_git = fake_remote_git(options.value("fake", Json::object()), std::move(calls));
    return request;
}

merge::PublishRequest publish_request(const Json& options, std::shared_ptr<Json> calls) {
    merge::PublishRequest request;
    request.repository = options.value("repository", Json::object());
    request.pull_request = options.value("pullRequest", Json::object());
    request.expected_base_sha = options.value("expectedBaseSha", std::string());
    request.merge_commit_sha = field(options, "mergeCommitSha");
    request.prepared_tag = optional_string(options, "preparedTag");
    request.defer_push = options.value("deferPush", false);
    request.env = env_of(options.value("env", Json::object()));
    request.create_client = fake_release_client(options.value("fake", Json::object()), std::move(calls));
    return request;
}

/** The GitHub Workflow push stand-in: records { cwd, args } and fails when asked to. */
merge::PlainPush recording_plain_push(const Json& options, std::shared_ptr<Json> pushes) {
    const std::optional<std::string> failure = optional_string(options, "pushError");
    return [failure, pushes](const merge::PlainPushRequest& request) {
        merge::PlainPushRequest recorded = request;
        recorded.run_push = [pushes, failure](const std::string& cwd, const std::vector<std::string>& args,
                                              const cli::Env&) {
            Json entry = Json::object();
            entry["cwd"] = cwd;
            entry["args"] = strings_json(args);
            pushes->push_back(entry);
            if (failure) throw cli::CliError(*failure);
            return std::string();
        };
        merge::push_with_local_credentials(recorded);
    };
}

/**
 * The Node twin's publishPendingPublications: an in-memory store, merge roots by repository and a
 * scripted publish that records each request and answers from `answers` ({ throw } fails it).
 */
Json publish_pending(const Json& input) {
    auto publishes = std::make_shared<Json>(Json::array());
    auto updates = std::make_shared<Json>(Json::array());
    auto next = std::make_shared<std::size_t>(0);
    const Json answers = input.value("answers", Json::array());
    const Json roots = input.value("mergeRoots", Json::object());
    merge::PublishPendingOptions options;
    options.store.list_repositories = [&input] { return input.value("repositories", Json::array()); };
    options.store.list_pull_requests = [&input] { return input.value("pullRequests", Json::array()); };
    options.store.update_pull_request = [updates](const Json& id, const Json& patch) {
        updates->push_back(Json::object({{"id", id}, {"patch", patch}}));
    };
    const Json* filter = js::get(&input, "repository");
    if (js::truthy(filter)) options.repository = js::to_string(filter);
    options.env = env_of(input.value("env", Json::object()));
    options.resolve_merge_root = [roots](const Json& repository) {
        return js::to_string(js::get(&roots, js::to_string(js::get(&repository, "repository"))));
    };
    options.now = [] { return std::string("<now>"); };
    options.publish = [publishes, next, answers](const merge::PublishRequest& request) -> Json {
        publishes->push_back(Json::object({
            {"repository", request.repository},
            {"pullRequest", request.pull_request},
            {"expectedBaseSha", request.expected_base_sha},
            {"mergeCommitSha", request.merge_commit_sha},
            {"preparedTag", optional_json(request.prepared_tag)},
        }));
        if (*next >= answers.size()) throw cli::CliError("no answer");
        const Json answer = answers[(*next)++];
        if (answer.contains("throw")) throw cli::CliError(answer["throw"].get<std::string>());
        return answer;
    };
    Json out = Json::object();
    try {
        out["result"] = merge::publish_pending_publications(options);
    } catch (const js::ThrownError& error) {
        out["error"] = Json::object({{"name", error.name()}, {"message", error.what()}});
    } catch (const cli::CliError& error) {
        out["error"] = Json::object({{"name", "RevisorError"}, {"message", error.what()}});
    }
    out["publishes"] = *publishes;
    out["updates"] = *updates;
    return out;
}

/** The records of a manual release's stand-ins: the App, the remote git, the plain push and the notices. */
struct ReleaseRecord {
    std::shared_ptr<Json> client_calls = std::make_shared<Json>(Json::array());
    std::shared_ptr<Json> remote_calls = std::make_shared<Json>(Json::array());
    std::shared_ptr<Json> pushes = std::make_shared<Json>(Json::array());
    std::shared_ptr<Json> notices = std::make_shared<Json>(Json::array());

    void into(Json& out) const {
        out["clientCalls"] = *client_calls;
        out["remoteCalls"] = *remote_calls;
        out["pushes"] = *pushes;
        out["notices"] = *notices;
    }
};

/** The Node twin's releaseFakes: what publishManualRelease calls out to, recorded. */
void apply_release_fakes(merge::ManualReleaseRequest& request, const Json& options, const ReleaseRecord& record) {
    const Json fake = options.value("fake", Json::object());
    request.create_client = fake_release_client(fake, record.client_calls);
    request.remote_git = fake_remote_git(fake, record.remote_calls);
    request.plain_push = recording_plain_push(options, record.pushes);
    const std::optional<std::string> notify_error = optional_string(options, "notifyError");
    auto notices = record.notices;
    request.notify = [notices, notify_error](const Json& event) {
        notices->push_back(event);
        if (notify_error) throw std::runtime_error(*notify_error);
    };
    request.now = [] { return std::string("<now>"); };
}

Json error_json(std::exception_ptr error) {
    try {
        std::rethrow_exception(error);
    } catch (const worker::WorkspaceError& e) {
        Json out = Json::object({{"name", e.name()}, {"message", e.what()}});
        if (e.exit_code()) out["exitCode"] = *e.exit_code();
        return out;
    } catch (const js::ThrownError& e) {
        return Json::object({{"name", e.name()}, {"message", e.what()}});
    } catch (const cli::CliError& e) {
        return Json::object({{"name", "RevisorError"}, {"message", e.what()}});
    } catch (const std::exception& e) {
        return Json::object({{"name", "Error"}, {"message", e.what()}});
    }
}

Json publish_manual(const Json& options) {
    ReleaseRecord record;
    merge::ManualReleaseRequest request;
    request.repository = options.value("repository", Json::object());
    request.kind = options.value("kind", std::string());
    request.expected_version = options.value("expectedVersion", std::string());
    request.title = options.value("title", std::string());
    request.notes = options.value("notes", std::string());
    if (options.contains("githubRelease")) request.github_release = options["githubRelease"];
    request.env = env_of(options.value("env", Json::object()));
    apply_release_fakes(request, options, record);
    Json out = Json::object();
    try {
        out["result"] = merge::publish_manual_release(request);
    } catch (...) {
        out["error"] = error_json(std::current_exception());
    }
    record.into(out);
    return out;
}

bool is_full_sha(const std::string& value) {
    if (value.size() != 40) return false;
    for (char c : value)
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
    return true;
}

/** The Node twin's releaseService: an in-memory store, a recorded merge-base advance and the release fakes. */
Json release_service(const Json& input) {
    ReleaseRecord record;
    auto advances = std::make_shared<Json>(Json::array());
    const Json repositories = input.value("repositories", Json::array());
    const Json pull_requests = input.value("pullRequests", Json::array());
    merge::PublicationCoordinator coordinator;
    merge::ReleaseServiceOptions options;
    options.list_repositories = [repositories] { return repositories; };
    options.get_repository = [repositories](const std::string& name) {
        for (const Json& repository : repositories)
            if (js::to_string(js::get(&repository, "repository")) == name) return repository;
        return Json(nullptr);
    };
    options.list_pull_requests = [pull_requests] { return pull_requests; };
    options.state_path = "/state/revisor.db";
    options.coordinator = &coordinator;
    options.env = env_of(input.value("env", Json::object()));
    options.publish = [&input, &record](const merge::ManualReleaseRequest& request) {
        merge::ManualReleaseRequest faked = request;
        apply_release_fakes(faked, input, record);
        return merge::publish_manual_release(faked);
    };
    options.advance_merge_base = [advances](const Json& repository, const std::string& state_path,
                                            const std::string& base_ref, const std::string& parent,
                                            const std::string& bootstrap) {
        advances->push_back(Json::object({{"repository", js::get(&repository, "repository") ? repository["repository"] : Json()},
                                          {"statePath", state_path},
                                          {"baseRef", base_ref},
                                          {"parent", is_full_sha(parent)},
                                          {"bootstrap", is_full_sha(bootstrap)}}));
        return Json::object({{"status", "advanced"}});
    };
    const std::string method = input.value("method", std::string());
    const Json method_args = input.value("args", Json::array());
    const auto arg_string = [&](std::size_t i) { return js::to_string(i < method_args.size() ? &method_args[i] : nullptr); };
    const Json undefined(Json::value_t::discarded);
    Json out = Json::object();
    try {
        merge::ReleaseService service(options);
        if (method == "listProjects") out["result"] = service.list_projects();
        else if (method == "initialize") out["result"] = service.initialize(arg_string(0), method_args.size() > 1 ? method_args[1] : undefined);
        else if (method == "release") out["result"] = service.release(arg_string(0), method_args.size() > 1 ? method_args[1] : undefined);
        else out["result"] = service.release_state(arg_string(0));
    } catch (...) {
        out["error"] = error_json(std::current_exception());
    }
    record.into(out);
    out["advances"] = *advances;
    return out;
}

Json squash_merge(const Json& options) {
    auto client_calls = std::make_shared<Json>(Json::array());
    auto remote_calls = std::make_shared<Json>(Json::array());
    Json logs = Json::array();
    Json events = Json::array();
    Json scans = Json::array();
    Json publishes = Json::array();
    Json reconciles = Json::array();
    const Json fake = options.value("fake", Json::object());
    merge::SquashMergeRequest request;
    request.repository = options.value("repository", Json::object());
    request.pull_request = options.value("pullRequest", Json::object());
    request.env = env_of(options.value("env", Json::object()));
    request.defer_push = options.value("deferPush", false);
    request.auto_merge = options.value("autoMerge", false);
    request.allow_system_failure_override = options.value("allowSystemFailureOverride", false);
    request.bypass = options.value("bypass", Json(nullptr));
    const Json scan_result = options.value("scan", Json::object());
    request.scan = [&scans, scan_result](const std::string&, const std::string& diff_base, const cli::Env&) {
        scans.push_back(diff_base);
        return scan_result;
    };
    request.create_client = fake_release_client(fake, client_calls);
    const Json publish_error = options.value("publishError", Json(nullptr));
    request.publish = [&publishes, publish_error](const merge::PublishRequest& publish) {
        Json entry = Json::object();
        entry["expectedBaseSha"] = publish.expected_base_sha;
        entry["mergeCommitSha"] = publish.merge_commit_sha;
        entry["preparedTag"] = optional_json(publish.prepared_tag);
        entry["deferPush"] = publish.defer_push;
        publishes.push_back(entry);
        if (publish_error.is_string()) throw cli::CliError(publish_error.get<std::string>());
        if (publish_error.is_object())
            throw merge::BaseMovedError(publish_error.value("message", std::string()));
        return merge::publish_merged_pull_request(publish);
    };
    const Json published = options.value("published", Json(nullptr));
    request.read_published_base = [published](const Json&, const std::string&, const cli::Env&) -> Json {
        if (published.is_object()) throw cli::CliError(published.value("error", std::string()));
        return published;
    };
    request.log = [&logs](const std::string& message) { logs.push_back(message); };
    request.log_event = [&events](const std::string& event, const Json& detail, const std::string& level) {
        events.push_back(Json::array({event, detail, level}));
    };
    request.reconcile_base = [&reconciles, fake, remote_calls](const Json& repository, const std::string& base_ref,
                                                               const cli::Env& env) {
        reconciles.push_back(base_ref);
        merge::ReconcileOptions reconcile;
        reconcile.env = env;
        reconcile.create_client = [fake](const cli::Env& inner) -> std::shared_ptr<merge::GitHubClient> {
            cli::config::read_github_app_credentials(inner);
            return std::make_shared<FakeGitHub>(fake);
        };
        reconcile.remote_git = fake_remote_git(fake, remote_calls);
        return merge::reconcile_base_with_remote(repository, base_ref, reconcile);
    };
    Json out = Json::object();
    Json failure = Json(nullptr);
    try {
        out["result"] = merge::squash_merge_local_pull_request(request);
    } catch (const merge::MergeConflictError& error) {
        failure = Json::object({{"name", error.name()}, {"message", error.what()},
                                {"conflictedPaths", strings_json(error.conflicted_paths())}});
    } catch (const worker::WorkspaceError& error) {
        failure = Json::object({{"name", error.name()}, {"message", error.what()}});
        if (error.exit_code()) failure["exitCode"] = *error.exit_code();
    } catch (const js::ThrownError& error) {
        failure = Json::object({{"name", error.name()}, {"message", error.what()}});
    } catch (const cli::CliError& error) {
        failure = Json::object({{"name", "RevisorError"}, {"message", error.what()}});
    } catch (const std::exception& error) {
        failure = Json::object({{"name", "Error"}, {"message", error.what()}});
    }
    if (!failure.is_null()) out["error"] = failure;
    out["logs"] = logs;
    out["events"] = events;
    out["scans"] = scans;
    out["publishes"] = publishes;
    out["reconciles"] = reconciles;
    out["clientCalls"] = *client_calls;
    out["remoteCalls"] = *remote_calls;
    return out;
}

std::optional<Json> publish_call(const std::string& name, const Json& args) {
    if (name == "isReleaseTag") return Json(merge::is_release_tag(str(args, 0)));
    if (name == "latestReleaseTag") return optional_json(merge::latest_release_tag(strings(at(args, 0))));
    if (name == "nextManualReleaseTag") return Json(merge::next_manual_release_tag(str(args, 0), str(args, 1)));
    if (name == "classifyReleaseKind") {
        const Json& previous = at(args, 0);
        return Json(merge::classify_release_kind(
            previous.is_string() ? std::optional<std::string>(previous.get<std::string>()) : std::nullopt, str(args, 1)));
    }
    if (name == "selectReleaseTag") {
        const Json& options = at(args, 0);
        const merge::ReleaseSelection selection =
            merge::select_release_tag(strings(options.value("releasedTags", Json::array())), field(options, "localVersion"));
        return Json::object({{"tag", optional_json(selection.tag)}, {"kind", selection.kind}});
    }
    if (name == "composeReleaseNotes") {
        const Json& options = at(args, 0);
        return Json(merge::compose_release_notes(field(options, "repository"), optional_string(options, "tag"),
                                                 optional_string(options, "previousTag"), field(options, "kind"),
                                                 changes_of(options.value("changes", Json::array()))));
    }
    if (name == "composeManualReleaseNotes") {
        const Json& options = at(args, 0);
        merge::ManualReleaseNotes input;
        input.title = options.value("title", std::string());
        input.body = options.value("body", std::string());
        input.repository = field(options, "repository");
        input.current_version = field(options, "currentVersion");
        input.tag = field(options, "tag");
        input.previous_tag = optional_string(options, "previousTag");
        input.kind = field(options, "kind");
        input.commit_sha = field(options, "commitSha");
        return Json(merge::compose_manual_release_notes(input));
    }
    if (name == "resolveVersionRootPath") return Json(merge::resolve_version_root_path(at(args, 0)));
    if (name == "inspectLocalVersionState") return merge::inspect_local_version_state(str(args, 0));
    if (name == "prepareRegisteredVersionFile") return merge::prepare_registered_version_file(str(args, 0));
    if (name == "initializeLocalVersion") {
        Json bootstrap = Json(nullptr);
        Json out = Json::object();
        out["version"] = merge::initialize_local_version(str(args, 0), str(args, 1), str(args, 2),
                                                         [&bootstrap](const std::string& parent, const std::string& sha) {
                                                             bootstrap = Json::object({{"parentSha", parent}, {"bootstrapSha", sha}});
                                                         });
        out["bootstrap"] = bootstrap;
        return out;
    }
    if (name == "assertLocalVersionUnchanged") {
        merge::assert_local_version_unchanged(str(args, 0), str(args, 1), str(args, 2));
        return Json(nullptr);
    }
    if (name == "assertLocalVersionUnchangedAgainstRegisteredBase") {
        const Json& refs = at(args, 1);
        merge::assert_local_version_unchanged_against_registered_base(at(args, 0), field(refs, "baseRef"),
                                                                      field(refs, "headRef"));
        return Json(nullptr);
    }
    if (name == "listLocalReleaseTags") return strings_json(merge::list_local_release_tags(str(args, 0), str(args, 1)));
    if (name == "listRemoteReleaseTags") {
        const Json& options = at(args, 0);
        auto calls = std::make_shared<Json>(Json::array());
        Json out = Json::object();
        out["tags"] = strings_json(merge::list_remote_release_tags(
            field(options, "repository"), field(options, "rootPath"), options.value("token", std::string()),
            env_of(options.value("env", Json::object())), fake_remote_git(options.value("fake", Json::object()), calls)));
        out["remoteCalls"] = *calls;
        return out;
    }
    if (name == "rememberPreparedMerge") {
        merge::remember_prepared_merge(str(args, 0), at(args, 1), str(args, 2));
        return Json(nullptr);
    }
    if (name == "forgetPreparedMerge") {
        merge::forget_prepared_merge(str(args, 0), at(args, 1), str(args, 2));
        return Json(nullptr);
    }
    if (name == "forgetPreparedReleaseTag") {
        merge::forget_prepared_release_tag(str(args, 0), str(args, 1), str(args, 2));
        return Json(nullptr);
    }
    if (name == "findPreparedMerge") return merge::find_prepared_merge(str(args, 0), at(args, 1));
    if (name == "createLocalReleaseTag") {
        const Json& options = at(args, 0);
        return Json::object({{"created", merge::create_local_release_tag(field(options, "rootPath"),
                                                                         field(options, "mergeCommitSha"),
                                                                         field(options, "tag"), field(options, "message"))}});
    }
    if (name == "pushPublishedCommit" || name == "pushReleaseAtomically") {
        auto calls = std::make_shared<Json>(Json::array());
        const merge::PushRequest request = push_request(at(args, 0), calls);
        Json out = Json::object();
        try {
            if (name == "pushPublishedCommit") merge::push_published_commit(request);
            else merge::push_release_atomically(request);
        } catch (const worker::WorkspaceError& error) {
            out["error"] = Json::object({{"name", error.name()}, {"message", error.what()}});
            if (error.exit_code()) out["error"]["exitCode"] = *error.exit_code();
        } catch (const js::ThrownError& error) {
            out["error"] = Json::object({{"name", error.name()}, {"message", error.what()}});
        } catch (const cli::CliError& error) {
            out["error"] = Json::object({{"name", "RevisorError"}, {"message", error.what()}});
        }
        out["remoteCalls"] = *calls;
        return out;
    }
    if (name == "resolvePublishRemoteUrl") {
        const Json& options = at(args, 0);
        return Json(merge::resolve_publish_remote_url(field(options, "repository"),
                                                      optional_string(options, "registeredRootPath"),
                                                      merge::default_local_git()));
    }
    if (name == "pushWithLocalCredentials") {
        const Json& options = at(args, 0);
        auto pushes = std::make_shared<Json>(Json::array());
        merge::PlainPushRequest request;
        request.repository = field(options, "repository");
        request.root_path = field(options, "rootPath");
        request.registered_root_path = optional_string(options, "registeredRootPath");
        request.base_ref = field(options, "baseRef");
        request.merge_commit_sha = field(options, "mergeCommitSha");
        request.tag = optional_string(options, "tag");
        request.env = env_of(options.value("env", Json::object()));
        Json out = Json::object();
        recording_plain_push(options, pushes)(request);
        out["pushes"] = *pushes;
        return out;
    }
    if (name == "classifyPreparedMerge") {
        const Json& options = at(args, 0);
        const Json published = options.value("published", Json(nullptr));
        return merge::classify_prepared_merge(
            options.value("repository", Json::object()), options.value("pullRequest", Json::object()),
            options.value("prepared", Json::object()), field(options, "baseSha"),
            env_of(options.value("env", Json::object())),
            [published](const Json&, const std::string&, const cli::Env&) -> Json {
                if (published.is_object()) throw cli::CliError(published.value("error", std::string()));
                return published;
            });
    }
    if (name == "readPublishedBaseSha") {
        const Json& options = at(args, 0);
        auto calls = std::make_shared<Json>(Json::array());
        auto client_calls = std::make_shared<Json>(Json::array());
        const Json fake = options.value("fake", Json::object());
        Json out = Json::object();
        out["sha"] = merge::default_read_published_base(fake_release_client(fake, client_calls), fake_remote_git(fake, calls))(
            options.value("repository", Json::object()), field(options, "baseRef"),
            env_of(options.value("env", Json::object())));
        out["remoteCalls"] = *calls;
        return out;
    }
    if (name == "prepareRelease") {
        const Json& options = at(args, 0);
        const merge::PreparedRelease release = merge::prepare_release(
            options.value("repository", Json::object()), field(options, "mergeCommitSha"),
            optional_string(options, "preparedTag"), field(options, "localVersion"),
            strings(options.value("releasedTags", Json::array())));
        return Json::object({{"tag", optional_json(release.tag)}, {"releaseNotes", release.release_notes}});
    }
    if (name == "publishWithoutGitHub") {
        const Json& options = at(args, 0);
        return merge::publish_without_github(options.value("repository", Json::object()),
                                             options.value("pullRequest", Json::object()), field(options, "mergeCommitSha"),
                                             optional_string(options, "preparedTag"), field(options, "localVersion"),
                                             field(options, "reason"));
    }
    if (name == "publishWithGitHubWorkflow") {
        const Json& options = at(args, 0);
        auto pushes = std::make_shared<Json>(Json::array());
        Json out = Json::object();
        out["result"] = merge::publish_with_github_workflow(
            options.value("repository", Json::object()), options.value("pullRequest", Json::object()),
            field(options, "mergeCommitSha"), optional_string(options, "preparedTag"), field(options, "localVersion"),
            env_of(options.value("env", Json::object())), recording_plain_push(options, pushes));
        out["pushes"] = *pushes;
        return out;
    }
    if (name == "publishMergedPullRequest") {
        const Json& options = at(args, 0);
        auto calls = std::make_shared<Json>(Json::array());
        merge::PublishRequest request = publish_request(options, calls);
        auto pushes = std::make_shared<Json>(Json::array());
        request.plain_push = recording_plain_push(options, pushes);
        Json out = Json::object();
        try {
            out["result"] = merge::publish_merged_pull_request(request);
        } catch (const worker::WorkspaceError& error) {
            out["error"] = Json::object({{"name", error.name()}, {"message", error.what()}});
            if (error.exit_code()) out["error"]["exitCode"] = *error.exit_code();
        } catch (const js::ThrownError& error) {
            out["error"] = Json::object({{"name", error.name()}, {"message", error.what()}});
        } catch (const cli::CliError& error) {
            out["error"] = Json::object({{"name", "RevisorError"}, {"message", error.what()}});
        }
        out["clientCalls"] = *calls;
        out["pushes"] = *pushes;
        return out;
    }
    if (name == "squashMergeLocalPullRequest") return squash_merge(at(args, 0));
    if (name == "publishPendingPublications") return publish_pending(at(args, 0));
    if (name == "resolveManualReleaseChannel") {
        const Json& options = at(args, 0);
        const Json* github_release = js::get(&options, "githubRelease");
        return merge::resolve_manual_release_channel(options.value("repository", Json::object()),
                                                     env_of(options.value("env", Json::object())), github_release);
    }
    if (name == "syncPackageVersion") {
        const Json& options = at(args, 0);
        return merge::sync_package_version(field(options, "rootPath"), field(options, "version"));
    }
    if (name == "collectRepositoryChanges") {
        const Json& options = at(args, 0);
        const Json* from = js::get(&options, "from");
        const Json* to = js::get(&options, "to");
        return merge::collect_repository_changes(
            options.value("repository", Json::object()),
            js::nullish(from) ? std::nullopt : std::optional<std::string>(js::to_string(from)),
            js::nullish(to) ? std::nullopt : std::optional<std::string>(js::to_string(to)),
            options.value("pullRequests", Json::array()));
    }
    if (name == "publishManualRelease") return publish_manual(at(args, 0));
    if (name == "releaseService") return release_service(at(args, 0));
    return std::nullopt;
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
                                          field(options, "baseRef"),
                                          options.contains("checkout") && options["checkout"].is_string()
                                              ? options["checkout"].get<std::string>()
                                              : std::string("full"));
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
    if (auto value = publish_call(name, args)) return *value;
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
