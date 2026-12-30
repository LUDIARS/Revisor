// Domain: native-parity
// `revisor-native local-pr`: drives service::LocalPrService for native/tests/parity/local-pr-parity.mjs,
// which builds the Node LocalPrService over a copy of the same repositories with the same fakes:
// the merge, the merge-repository preparation, the base refresh and probe, the checkout sync and
// inspection, the push-guard installation and every notifier. The state store, the job store, the
// persistent queue and its reporter are the real ones, so the board projection is compared whole.
//
//   start: { "env": {...}, "statePath": "...", "settings": {...} }   ->  { "ready": true }
//   { "call": "<name>", "args": [ ... ] }  ->  { "value": ... }  or  { "error": { "name", "message" } }
#include "tools/local_pr_runner.hpp"

#include "cli/push_guard_install.hpp"
#include "common/js_ops.hpp"
#include "common/js_value.hpp"
#include "merge/merge_errors.hpp"
#include "merge/release_publisher.hpp"
#include "server/request_handler.hpp"
#include "service/local_pr_service.hpp"
#include "store/job_store.hpp"
#include "store/state_store.hpp"
#include "worker/local_reporter.hpp"
#include "worker/worker_spawn.hpp"

#include "lapilli/json.hpp"

#include <iostream>
#include <string>

namespace revisor::tools {
namespace {

using lapilli::Json;

void send(const Json& message) {
    std::cout << lapilli::json::stringify(message) << "\n";
    std::cout.flush();
}

Json wire(const Json& value) {
    if (value.is_discarded()) {
        Json marker = Json::object();
        marker["$undefined"] = true;
        return marker;
    }
    Json copy = value;
    server::strip_undefined(copy);
    return copy;
}

const Json& arg(const Json& args, std::size_t index) {
    static const Json missing = Json(Json::value_t::discarded);
    return args.is_array() && index < args.size() ? args[index] : missing;
}

std::optional<Json> optional_patch(const Json& patch) {
    if (patch.is_discarded()) return std::nullopt;
    return patch;
}

/** The scripted collaborators; `config` is replaced (merged) by the "configure" call. */
struct Fakes {
    Json config = Json::object();
    Json records = Json::array();

    const Json* option(const char* key) const { return js::get(&config, key); }

    void record(const char* fake, Json detail) {
        Json entry = Json::object();
        entry["fake"] = fake;
        entry["detail"] = std::move(detail);
        records.push_back(std::move(entry));
    }

    [[noreturn]] void throw_configured(const Json& spec) const {
        const std::string name = js::to_string(js::get(&spec, "name"));
        const std::string message = js::to_string(js::get(&spec, "message"));
        if (name == "MergeConflictError") {
            std::vector<std::string> paths;
            if (const Json* list = js::get(&spec, "conflictedPaths"); js::is_array(list)) {
                for (const Json& path : *list) paths.push_back(js::to_string(&path));
            }
            throw merge::MergeConflictError(message, std::move(paths));
        }
        if (name == "StaleReviewError") {
            const Json* head = js::get(&spec, "headSha");
            throw merge::StaleReviewError(message, js::nullish(head) ? std::nullopt : std::optional<std::string>(js::to_string(head)));
        }
        if (name == "RevisorError") throw worker::WorkspaceError(message, std::nullopt, "RevisorError");
        throw js::ThrownError("Error", message);
    }
};

Json error_json(const std::exception& error) {
    Json failure = Json::object();
    if (const auto* workspace = dynamic_cast<const worker::WorkspaceError*>(&error)) failure["name"] = workspace->name();
    else if (const auto* thrown = dynamic_cast<const js::ThrownError*>(&error)) failure["name"] = thrown->name();
    else failure["name"] = "Error";
    failure["message"] = error.what();
    return failure;
}

} // namespace

int run_local_pr_protocol() {
    std::string line;
    if (!std::getline(std::cin, line)) return 1;
    const Json start = Json::parse(line);
    lapilli::process::EnvList variables;
    const Json env_object = start.value("env", Json::object());
    for (const auto& [key, value] : env_object.items()) {
        if (value.is_string()) variables.emplace_back(key, value.get<std::string>());
    }
    const cli::Env env(std::move(variables));
    const std::string state_path = start.value("statePath", std::string());
    int store_ids = 0;
    int job_ids = 0;
    int clock = 0;
    const auto tick = [&clock] {
        ++clock;
        char buffer[32];
        std::snprintf(buffer, sizeof buffer, "2026-12-01T%02d:%02d:00.000Z", (clock / 60) % 24, clock % 60);
        return std::string(buffer);
    };
    store::LocalPrStoreOptions store_options;
    store_options.path = state_path;
    store_options.legacy_path = state_path + ".state.json";
    store_options.now = tick;
    store_options.create_id = [&store_ids] { return "pr-" + std::to_string(++store_ids); };
    store::LocalPrStore state(env, store_options);
    store::JobStoreOptions job_options;
    job_options.path = state_path;
    job_options.legacy_path = state_path + ".jobs.json";
    job_options.now = tick;
    job_options.create_id = [&job_ids] { return "job-" + std::to_string(++job_ids); };
    store::JobStore jobs(env, job_options);
    Json settings = start.value("settings", Json::object());
    Fakes fakes;

    worker::ReporterStore reporter_store;
    reporter_store.get_pull_request = [&state](const Json& id) { return state.get_pull_request(id); };
    reporter_store.update_pull_request = [&state](const Json& id, const Json& patch) {
        state.update_pull_request(id, optional_patch(patch));
    };
    reporter_store.update_pull_request_with = [&state](const Json& id, const std::function<Json(const Json&)>& create) {
        return state.update_pull_request_with(id, [&create](Json current) { return optional_patch(create(current)); });
    };
    reporter_store.append_pull_request_event = [&state](const Json& id, const Json& event) {
        state.append_pull_request_event(id, event);
    };
    reporter_store.path = state.path();
    worker::ReporterOptions reporter_options;
    reporter_options.now = tick;
    worker::LocalPrReporter reporter(reporter_store, reporter_options);
    worker::PersistentQueueOptions queue_options;
    queue_options.jobs = &jobs;
    queue_options.reporter = &reporter;
    queue_options.start_worker = [&fakes](const std::string&) { fakes.record("startWorker", Json::object()); };
    worker::PersistentReviewQueue queue(queue_options);
    merge::PublicationCoordinator coordinator;

    service::LocalPrServiceOptions options;
    options.store = &state;
    options.queue.submit = [&queue](const Json& request, bool force) { return queue.submit(request, force); };
    options.queue.promote = [&queue](const Json& id) { return queue.promote(id); };
    options.jobs = &jobs;
    options.guard_needs_install = [&fakes](const service::GuardOptions& guard) {
        Json detail = Json::object();
        detail["repoPath"] = guard.repo_path;
        detail["cliPath"] = guard.cli_path;
        detail["statePath"] = guard.state_path;
        fakes.record("guardNeedsInstall", detail);
        return js::truthy(fakes.option("needsInstall"));
    };
    options.install_guard = [&fakes](const service::GuardOptions& guard) {
        Json detail = Json::object();
        detail["repoPath"] = guard.repo_path;
        fakes.record("installGuard", detail);
        return guard.repo_path + "/.git/revisor-hooks/pre-push";
    };
    options.merge = [&fakes](const service::MergeCall& call) -> Json {
        Json detail = Json::object();
        detail["repository"] = call.repository;
        detail["pullRequestId"] = *js::get(&call.pull_request, "id");
        const Json* check_status = js::get(&call.pull_request, "checkStatus");
        detail["checkStatus"] = check_status == nullptr ? Json(nullptr) : *check_status;
        detail["allowSystemFailureOverride"] = call.allow_system_failure_override;
        detail["autoMerge"] = call.auto_merge;
        detail["deferPush"] = call.defer_push;
        detail["bypass"] = call.bypass.is_discarded() ? Json(nullptr) : call.bypass;
        fakes.record("merge", detail);
        const Json* spec = fakes.option("merge");
        if (const Json* error = js::get(spec, "error"); js::truthy(error)) fakes.throw_configured(*error);
        const Json* result = js::get(spec, "result");
        return result == nullptr ? Json(std::string(40, 'f')) : *result;
    };
    options.prepare_merge = [&fakes](const Json& repository, const Json& pull_request, const std::string& path) -> Json {
        Json detail = Json::object();
        detail["repository"] = *js::get(&repository, "repository");
        detail["pullRequestId"] = *js::get(&pull_request, "id");
        detail["statePath"] = path;
        fakes.record("prepareMerge", detail);
        if (const Json* error = fakes.option("prepareMergeError"); js::truthy(error)) {
            throw js::ThrownError("Error", js::to_string(error));
        }
        Json merge_repository = Json::object();
        merge_repository["repository"] = *js::get(&repository, "repository");
        merge_repository["rootPath"] = *fakes.option("mergeRoot");
        return merge_repository;
    };
    options.refresh_review_base = [&fakes](const Json& merge_repository, const Json& base_ref) {
        Json detail = Json::object();
        detail["rootPath"] = *js::get(&merge_repository, "rootPath");
        detail["baseRef"] = base_ref.is_discarded() ? Json(nullptr) : base_ref;
        fakes.record("refreshReviewBase", detail);
    };
    const auto make_probe = [&fakes]() {
        return [&fakes](const Json& merge_repository, const Json& base_ref, const Json& head_sha) -> Json {
            Json detail = Json::object();
            detail["rootPath"] = *js::get(&merge_repository, "rootPath");
            detail["baseRef"] = base_ref;
            detail["headSha"] = head_sha;
            fakes.record("probeMergeability", detail);
            const Json* probe = fakes.option("probe");
            if (js::equals(probe, "throw")) throw js::ThrownError("Error", "probe failed");
            return probe == nullptr ? Json(nullptr) : *probe;
        };
    };
    options.probe_mergeability = make_probe();
    options.log_merge_failure = [&fakes](const merge::FailureText& error, const Json&, const Json& pull_request,
                                         const Json& merge_root_path) {
        Json detail = Json::object();
        detail["name"] = error.name;
        detail["message"] = error.message;
        detail["pullRequestId"] = *js::get(&pull_request, "id");
        detail["mergeRootPath"] = merge_root_path;
        fakes.record("logMergeFailure", detail);
    };
    options.sync_checkout = [&fakes](const Json& source, const Json& merge_root, const Json& base_ref) -> Json {
        Json detail = Json::object();
        detail["sourceRootPath"] = source;
        detail["mergeRootPath"] = merge_root;
        detail["baseRef"] = base_ref;
        fakes.record("syncCheckout", detail);
        const Json* sync = fakes.option("sync");
        if (sync != nullptr) return *sync;
        Json synced = Json::object();
        synced["synced"] = true;
        return synced;
    };
    options.inspect_checkout = [&fakes](const Json& repo_path, const Json& base_ref, const Json& merge_commit_sha) -> Json {
        Json detail = Json::object();
        detail["repoPath"] = repo_path;
        detail["baseRef"] = base_ref;
        detail["mergeCommitSha"] = merge_commit_sha;
        fakes.record("inspectCheckout", detail);
        const Json* inspect = fakes.option("inspect");
        if (const Json* error = js::get(inspect, "throw"); js::truthy(error)) throw js::ThrownError("Error", js::to_string(error));
        if (inspect != nullptr) return *inspect;
        Json in_sync = Json::object();
        in_sync["state"] = "in_sync";
        return in_sync;
    };
    options.prepare_version_file = [](const std::string& root) { merge::prepare_registered_version_file(root); };
    options.cli_path = "/opt/revisor/cli";
    options.env = env;
    options.load_settings = [&settings] { return settings; };
    options.log = [&fakes](const std::string& event, const Json& detail, const std::string& level) {
        Json entry = Json::object();
        entry["event"] = event;
        entry["detail"] = detail;
        entry["level"] = level;
        fakes.record("log", entry);
    };
    options.notify_lifecycle = [&fakes](const std::string& event, const Json& pull_request) {
        Json detail = Json::object();
        detail["event"] = event;
        detail["pullRequestId"] = *js::get(&pull_request, "id");
        fakes.record("notifyLifecycle", detail);
        if (js::truthy(fakes.option("notifyLifecycleThrows"))) throw js::ThrownError("Error", "notify failed");
    };
    options.notify_risk = [&fakes](const std::string& event, const Json& pull_request) {
        Json detail = Json::object();
        detail["event"] = event;
        detail["pullRequestId"] = *js::get(&pull_request, "id");
        fakes.record("notifyRisk", detail);
        return std::string("sent");
    };
    options.notify_review_restart = [&fakes](const Json& pull_request, const std::string& reason) {
        Json detail = Json::object();
        detail["pullRequestId"] = *js::get(&pull_request, "id");
        detail["reason"] = reason;
        fakes.record("notifyReviewRestart", detail);
    };
    options.publication_coordinator = &coordinator;
    options.write_stderr = [&fakes](const std::string& text) {
        Json detail = Json::object();
        detail["text"] = text;
        fakes.record("stderr", detail);
    };
    std::unique_ptr<service::LocalPrService> service;
    const auto build = [&] { service = std::make_unique<service::LocalPrService>(options); };
    build();

    Json ready = Json::object();
    ready["ready"] = true;
    send(ready);
    while (std::getline(std::cin, line)) {
        if (line.empty()) continue;
        const Json message = Json::parse(line);
        const std::string name = message.value("call", std::string());
        const Json args = message.value("args", Json::array());
        Json answer = Json::object();
        try {
            Json value;
            if (name == "configure") {
                fakes.config = arg(args, 0);
                // The probe is a constructor option: "none" leaves it out, as Node's service sees no function.
                service::LocalPrServiceOptions rebuilt = options;
                if (js::equals(fakes.option("probe"), "none")) rebuilt.probe_mergeability = nullptr;
                else rebuilt.probe_mergeability = make_probe();
                options = rebuilt;
                build();
                value = true;
            } else if (name == "settings") {
                settings = arg(args, 0);
                value = true;
            } else if (name == "drain") {
                value = fakes.records;
                fakes.records = Json::array();
            } else if (name == "registerRepository") {
                value = service->register_repository(arg(args, 0));
            } else if (name == "updateRepositoryNotify") {
                value = service->update_repository_notify(arg(args, 0), arg(args, 1));
            } else if (name == "submitPullRequest") {
                value = service->submit_pull_request(arg(args, 0));
            } else if (name == "retryPullRequest") {
                value = service->retry_pull_request(arg(args, 0), arg(args, 1).is_discarded() ? Json::object() : arg(args, 1));
            } else if (name == "promotePullRequest") {
                value = service->promote_pull_request(arg(args, 0), arg(args, 1).is_discarded() ? Json::object() : arg(args, 1));
            } else if (name == "closePullRequest") {
                value = service->close_pull_request(arg(args, 0), arg(args, 1).is_discarded() ? Json::object() : arg(args, 1));
            } else if (name == "recoverInterruptedReviews") {
                value = service->recover_interrupted_reviews();
            } else if (name == "mergePullRequest") {
                value = service->merge_pull_request(arg(args, 0), arg(args, 1).is_discarded() ? Json::object() : arg(args, 1));
            } else if (name == "sweepAutoMerge") {
                value = service->sweep_auto_merge();
            } else if (name == "autoMergeIfEligible") {
                value = service->auto_merge_if_eligible(arg(args, 0));
            } else if (name == "store.getPullRequest") {
                value = state.get_pull_request(arg(args, 0));
            } else if (name == "store.updatePullRequest") {
                value = state.update_pull_request(arg(args, 0), optional_patch(arg(args, 1)));
            } else if (name == "store.listPullRequests") {
                value = state.list_pull_requests();
            } else if (name == "store.getRepository") {
                value = state.get_repository(arg(args, 0));
            } else if (name == "jobs.list") {
                value = jobs.list();
            } else if (name == "jobs.settle") {
                value = jobs.settle(arg(args, 0), arg(args, 1), arg(args, 2));
            } else if (name == "pushGuardNeedsInstall" || name == "installPushGuard") {
                const Json& spec = arg(args, 0);
                cli::PushGuardInstall install{js::to_string(js::get(&spec, "repoPath")), js::to_string(js::get(&spec, "cliPath")),
                                              js::to_string(js::get(&spec, "statePath")),
                                              js::to_string(js::get(&spec, "nodePath"))};
                if (name == "pushGuardNeedsInstall") value = cli::push_guard_needs_install(install);
                else value = cli::install_push_guard(install);
            } else if (name == "appendSourceLinks") {
                value = service::append_source_links(arg(args, 0), &arg(args, 1));
            } else {
                throw js::ThrownError("Error", "unknown call " + name);
            }
            answer["value"] = wire(value);
        } catch (const std::exception& error) {
            answer["error"] = error_json(error);
        }
        send(answer);
    }
    service.reset();
    jobs.close();
    state.close();
    return 0;
}

} // namespace revisor::tools
