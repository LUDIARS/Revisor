// Domain: review-plan
#include "service/review_context.hpp"

#include "common/js_date.hpp"
#include "common/node_process.hpp"
#include "merge/publish_pending.hpp"
#include "merge/release_service.hpp"
#include "worker/merge_repository.hpp"

#include "cli/config_store.hpp"
#include "cli/push_guard_install.hpp"
#include "cli/service_log.hpp"
#include "common/js_ops.hpp"
#include "common/js_value.hpp"
#include "merge/base_reconcile.hpp"
#include "merge/base_relanding.hpp"
#include "merge/checkout_sync.hpp"
#include "merge/local_merge.hpp"
#include "merge/release_publisher.hpp"
#include "worker/merge_repository.hpp"
#include "worker/review_basis.hpp"
#include "worker/review_flow.hpp"
#include "worker/stage_child.hpp"
#include "worker/workspace.hpp"

#include "lapilli/fs.hpp"

#include <chrono>
#include <filesystem>
#include <iostream>
#include <utility>

namespace revisor::service {

namespace {

store::LocalPrStoreOptions state_options(const ReviewContextOptions& options) {
    store::LocalPrStoreOptions state;
    state.on_event = options.on_event;
    return state;
}

/** The native `revisor` CLI beside this executable: guard-push runs there without a JS runtime. */
std::string native_cli_path() {
    const std::filesystem::path self = lapilli::fs::from_utf8(worker::current_executable_path());
    const char* const name = node_process::is_windows() ? "revisor.exe" : "revisor";
    return lapilli::fs::to_utf8(self.parent_path() / name);
}

cli::PushGuardInstall guard_install(const GuardOptions& guard) {
    cli::PushGuardInstall install;
    install.repo_path = guard.repo_path;
    install.cli_path = guard.cli_path;
    install.state_path = guard.state_path;
    return install;
}

std::optional<Json> optional_patch(const Json& patch) {
    if (patch.is_discarded()) return std::nullopt;
    return patch;
}

const Json& arg(const Json& args, std::size_t index) {
    static const Json missing = Json(Json::value_t::discarded);
    return args.is_array() && index < args.size() ? args[index] : missing;
}

/** `options = {}` of the Node signatures. */
Json options_arg(const Json& args, std::size_t index) {
    const Json& value = arg(args, index);
    return value.is_discarded() || value.is_null() ? Json::object() : value;
}

} // namespace

LocalPrServiceOptions default_local_pr_service_options(const cli::Env& env, const std::string& cwd) {
    LocalPrServiceOptions options;
    options.env = env;
    options.cli_path = native_cli_path();
    options.merge = [env](const MergeCall& call) {
        merge::SquashMergeRequest request;
        request.repository = call.repository;
        request.pull_request = call.pull_request;
        request.env = env;
        request.defer_push = call.defer_push;
        request.auto_merge = call.auto_merge;
        request.progress = call.progress;
        request.allow_system_failure_override = call.allow_system_failure_override;
        request.bypass = call.bypass.is_discarded() ? Json(nullptr) : call.bypass;
        return merge::squash_merge_local_pull_request(request);
    };
    options.prepare_merge = [](const Json& repository, const Json& pull_request, const std::string& state_path) {
        return worker::prepare_merge_repository(repository, pull_request, state_path, worker::default_merge_git());
    };
    options.refresh_review_base = [env](const Json& merge_repository, const Json& base_ref) {
        merge::ReconcileOptions reconcile;
        reconcile.env = env;
        merge::refresh_review_base(merge_repository, js::to_string(&base_ref), reconcile,
                                   merge::service_merge_log(env, std::cerr));
    };
    options.probe_mergeability = [](const Json& merge_repository, const Json& base_ref, const Json& head_sha) {
        return merge::probe_base_mergeability(merge_repository, js::to_string(&base_ref), head_sha);
    };
    options.log_merge_failure = [](const merge::FailureText& error, const Json& repository, const Json& pull_request,
                                   const Json& merge_root_path) {
        merge::write_merge_failure_log(error, repository, pull_request, merge_root_path, js::iso_now(), std::cerr);
    };
    options.sync_checkout = [](const Json& source_root, const Json& merge_root, const Json& base_ref) {
        return merge::sync_source_checkout(&source_root, &merge_root, &base_ref);
    };
    options.inspect_checkout = [](const Json& repo_path, const Json& base_ref, const Json& merge_commit_sha) {
        return merge::inspect_checkout_sync(js::to_string(&repo_path), js::to_string(&base_ref), merge_commit_sha);
    };
    options.prepare_version_file = [](const std::string& root_path) { merge::prepare_registered_version_file(root_path); };
    options.guard_needs_install = [](const GuardOptions& guard) {
        return cli::push_guard_needs_install(guard_install(guard));
    };
    options.install_guard = [](const GuardOptions& guard) { return cli::install_push_guard(guard_install(guard)); };
    options.load_settings = [env] { return cli::config::read_settings(env); };
    options.log = [env](const std::string& event, const Json& detail, const std::string& level) {
        cli::service_log(env, std::cerr, event, detail, level);
    };
    // notifyRiskSystem({ baseUrl: optionalConcordiaUrl(cwd, true), ... }) with fetch's 5 s limit.
    options.notify_risk = [cwd](const std::string& event, const Json& pull_request) {
        const Json enabled(true);
        const std::optional<std::string> url = worker::optional_concordia_url(cwd, &enabled);
        const Json base_url = url ? Json(*url) : Json(nullptr);
        const Json event_value(event);
        const worker::HttpTransport http = worker::default_http_transport();
        const worker::RiskTransport transport = [http](const std::string& target, const std::string& body) {
            worker::HttpFailure failure;
            return http("POST", target, body, std::chrono::milliseconds(5000), &failure);
        };
        return worker::notify_risk_system(&base_url, &event_value, &pull_request, transport);
    };
    // notify_lifecycle and notify_review_restart need the state store: ReviewContext sets them.
    options.now = [] { return js::iso_now(); };
    options.write_stderr = [](const std::string& text) { std::cerr << text << std::flush; };
    return options;
}

void announce_lifecycle(const std::string& event, const Json& pull_request, store::LocalPrStore& store,
                        const cli::Env& env, const std::string& cwd, const worker::NoticePost& post) {
    const Json event_value(event);
    if (event == "merged" || event == "bypass_merged") {
        const Json* name = js::get(&pull_request, "repository");
        Json repository = store.get_repository(name == nullptr ? Json(Json::value_t::discarded) : *name);
        Json input = Json::object();
        input["repository"] = repository.is_discarded() ? Json(nullptr) : repository;
        input["event"] = "merged";
        input["text"] = worker::pull_request_lifecycle_message(&event_value, &pull_request);
        worker::RepositoryNotifyDeps deps = worker::default_repository_notify_deps(env, cwd);
        deps.post = post;
        worker::notify_repository_event(input, deps);
    }
    if (const std::optional<std::string> webhook = cli::config::optional_discord_webhook_url(env)) {
        const Json url(*webhook);
        worker::notify_pull_request_lifecycle_webhook(&event_value, &pull_request, &url, post);
        return;
    }
    const Json enabled(true);
    const std::optional<std::string> base = worker::optional_concordia_url(cwd, &enabled);
    const Json base_url = base ? Json(*base) : Json(nullptr);
    worker::notify_pull_request_lifecycle(&event_value, &pull_request, &base_url, post);
}

namespace {

/** optionalConcordiaUrl(cwd, readSettings(env).concordiaContextEnabled), as a JSON value. */
Json session_notice_url(const cli::Env& env, const std::string& cwd) {
    const Json settings = cli::config::read_settings(env);
    const std::optional<std::string> base = worker::optional_concordia_url(cwd, js::get(&settings, "concordiaContextEnabled"));
    return base ? Json(*base) : Json(nullptr);
}

} // namespace

ReviewContext::ReviewContext(ReviewContextOptions options)
    : options_(std::move(options)),
      store_(options_.env, state_options(options_)),
      jobs_(options_.env),
      coordination_(options_.coordination ? options_.coordination
                                          : std::make_shared<ReviewCoordination>(store_.path() + ".publication")),
      post_(worker::default_notice_post()),
      outbox_(store_.path(), store::resolve_db_target(options_.env)),
      journal_(store_.path(), store::resolve_db_target(options_.env)) {
    reporter_store_.get_pull_request = [this](const Json& id) { return store_.get_pull_request(id); };
    reporter_store_.update_pull_request = [this](const Json& id, const Json& patch) {
        store_.update_pull_request(id, optional_patch(patch));
    };
    reporter_store_.update_pull_request_with = [this](const Json& id,
                                                      const std::function<Json(const Json&)>& create) {
        return store_.update_pull_request_with(id, [&create](Json current) { return optional_patch(create(current)); });
    };
    reporter_store_.append_pull_request_event = [this](const Json& id, const Json& event) {
        store_.append_pull_request_event(id, event);
    };
    reporter_store_.path = store_.path();

    worker::ReporterOptions reporter_options;
    // afterCompleted: a review that lands goes straight on to the auto-merge.
    reporter_options.after_completed = [this](const Json& id) {
        if (service_) service_->auto_merge_if_eligible(id);
    };
    reporter_options.notify_completion = [this](const Json& pull_request) {
        tell_concordia(pull_request);
        worker::deliver_completion_notice(
            reporter_store_, pull_request,
            [this](const Json& current) {
                const Json base_url = session_notice_url(options_.env, options_.cwd);
                return worker::notify_review_completion(&current, &base_url, post_);
            },
            js::iso_now, {});
    };
    reporter_options.notify_review_status = [this](const std::string& event, const Json& pull_request) {
        // A passed review may go straight on to the merge: its completion notice tells which.
        if (event == "review_failed") tell_concordia(pull_request);
        announce_lifecycle(event, pull_request, store_, options_.env, options_.cwd, post_);
    };
    if (options_.quiet) {
        reporter_options.after_completed = [](const Json&) {};
        reporter_options.notify_completion = [](const Json&) {};
        reporter_options.notify_review_status = [](const std::string&, const Json&) {};
    } else {
        reporter_options.journal = [this](const std::string& job_id, const Json& fact) { journal_.add(job_id, fact); };
        reporter_options.jobs_ahead = [this](const Json& job) { return jobs_ahead(job); };
        reporter_options.basis = [this](const Json& job, const Json* previous) {
            return worker::review_basis(cli::config::read_settings(options_.env), job, previous);
        };
    }
    reporter_ = std::make_unique<worker::LocalPrReporter>(reporter_store_, reporter_options);

    worker::PersistentQueueOptions queue_options;
    queue_options.jobs = &jobs_;
    queue_options.reporter = reporter_.get();
    queue_options.start_worker = options_.start_worker;
    if (!queue_options.start_worker && !options_.quiet) {
        // Without this a job submitted after the last worker ended waits for the server's next start.
        queue_options.start_worker = [this](const std::string& jobs_path) {
            worker::EnsureWorkerOptions wake;
            wake.jobs_path = jobs_path;
            wake.cwd = options_.cwd;
            wake.env = options_.env.list();
            worker::ensure_review_worker(wake);
        };
    }
    queue_options.on_worker_error = options_.on_worker_error;
    queue_ = std::make_unique<worker::PersistentReviewQueue>(queue_options);

    LocalPrServiceOptions service_options = default_local_pr_service_options(options_.env, options_.cwd);
    service_options.store = &store_;
    service_options.jobs = &jobs_;
    service_options.queue.submit = [this](const Json& request, bool force) { return queue_->submit(request, force); };
    service_options.queue.promote = [this](const Json& id) { return queue_->promote(id); };
    service_options.publication_coordinator = &coordination_->publications;
    service_options.activity = coordination_->activity;
    service_options.defer_preparation = true;
    service_options.notify_returned = [this](const Json& pull_request) { tell_concordia(pull_request); };
    service_options.notify_lifecycle = [this](const std::string& event, const Json& pull_request) {
        tell_concordia(pull_request);
        announce_lifecycle(event, pull_request, store_, options_.env, options_.cwd, post_);
    };
    service_options.notify_abandoned = [this](const Json& jobs) {
        for (const Json& job : jobs) reporter_->superseded(job.value("id", Json()));
    };
    service_options.notify_review_restart = [this](const Json& pull_request, const std::string& reason) {
        const Json base_url = session_notice_url(options_.env, options_.cwd);
        merge::notify_review_restart(&pull_request, reason, &base_url, [this](const Json& message) {
            return Json(worker::notify_concordia(js::get(&message, "baseUrl"), js::get(&message, "sessionId"),
                                                 js::get(&message, "text"), post_));
        });
    };
    if (options_.quiet) {
        service_options.notify_returned = {};
        service_options.notify_lifecycle = [](const std::string&, const Json&) {};
        service_options.notify_review_restart = [](const Json&, const std::string&) {};
        service_options.notify_risk = [](const std::string&, const Json&) { return std::string("unavailable"); };
        // The shadow clones are the base: nothing is fetched from the hosting service.
        service_options.refresh_review_base = [](const Json&, const Json&) {};
    }
    service_ = std::make_unique<LocalPrService>(std::move(service_options));
}

std::int64_t ReviewContext::jobs_ahead(const Json& job) {
    const Json* lane = js::get(&job, "reviewLane");
    const Json* created = js::get(&job, "createdAt");
    std::int64_t ahead = 0;
    for (const Json& other : jobs_.state()["jobs"]) {
        const bool waits = js::equals(js::get(&other, "status"), "queued") && js::strict_equals(js::get(&other, "reviewLane"), lane);
        const Json* since = js::get(&other, "createdAt");
        if (waits && js::is_string(since) && js::is_string(created) && *since < *created) ++ahead;
    }
    return ahead;
}

void ReviewContext::tell_concordia(const Json& pull_request) {
    try {
        if (!cli::config::has_concordia_notice_token(options_.env)) return;
        if (const auto notice = worker::terminal_notice(pull_request)) outbox_.add(*notice);
    } catch (const std::exception& error) {
        std::cerr << "Revisor could not write a notice for Concordia: " << error.what() << "\n" << std::flush;
    }
}

ReviewContext::~ReviewContext() { close(); }

void ReviewContext::close() {
    std::lock_guard lock(calls_);
    if (closed_) return;
    closed_ = true;
    outbox_.close();
    journal_.close();
    store_.close();
    jobs_.close();
}

std::optional<Json> ReviewContext::call(std::string_view name, const Json& args) {
    using Call = Json (*)(LocalPrService&, const Json&);
    static const std::pair<std::string_view, Call> calls[] = {
        {"localPrService.registerRepository",
         [](LocalPrService& s, const Json& a) { return s.register_repository(arg(a, 0)); }},
        {"localPrService.submitPullRequest",
         [](LocalPrService& s, const Json& a) { return s.submit_pull_request(arg(a, 0)); }},
        {"localPrService.retryPullRequest",
         [](LocalPrService& s, const Json& a) { return s.retry_pull_request(arg(a, 0), options_arg(a, 1)); }},
        {"localPrService.promotePullRequest",
         [](LocalPrService& s, const Json& a) { return s.promote_pull_request(arg(a, 0), options_arg(a, 1)); }},
        {"localPrService.closePullRequest",
         [](LocalPrService& s, const Json& a) { return s.close_pull_request(arg(a, 0), options_arg(a, 1)); }},
        {"localPrService.mergePullRequest",
         [](LocalPrService& s, const Json& a) { return s.merge_pull_request(arg(a, 0), options_arg(a, 1)); }},
        {"localPrService.sweepAutoMerge", [](LocalPrService& s, const Json&) { return s.sweep_auto_merge(); }},
    };
    if (name == "publishPending") {
        // POST /v1/publish-pending: { repository } -> the batch summary.
        std::lock_guard lock(calls_);
        if (closed_) throw js::ThrownError("Error", "The review context is closed.");
        const Json* filter = js::get(args.is_array() && !args.empty() ? &args[0] : nullptr, "repository");
        merge::PublishPendingOptions options;
        options.store.list_repositories = [this] { return store_.list_repositories(); };
        options.store.list_pull_requests = [this] { return store_.list_pull_requests(); };
        options.store.update_pull_request = [this](const Json& id, const Json& patch) {
            store_.update_pull_request(id, patch);
        };
        if (js::is_string(filter) && !filter->get<std::string>().empty()) options.repository = filter->get<std::string>();
        options.env = options_.env;
        const Json state_path = store_.path();
        options.resolve_merge_root = [state_path](const Json& repository) {
            return worker::resolve_merge_repository_path(repository, &state_path);
        };
        options.coordinator = &coordination_->publications;
        try {
            return merge::publish_pending_publications(options);
        } catch (const worker::WorkspaceError& error) {
            throw js::ThrownError(error.name(), error.what(), error.code());
        }
    }
    if (name == "collectRepositoryChanges") {
        // GET /v1/repositories/:name/changes: { repository, from, to } with the store's local PRs.
        std::lock_guard lock(calls_);
        if (closed_) throw js::ThrownError("Error", "The review context is closed.");
        const Json input = args.is_array() && !args.empty() ? args[0] : Json::object();
        const Json* from = js::get(&input, "from");
        const Json* to = js::get(&input, "to");
        try {
            return merge::collect_repository_changes(
                input.value("repository", Json::object()),
                js::nullish(from) ? std::nullopt : std::optional<std::string>(js::to_string(from)),
                js::nullish(to) ? std::nullopt : std::optional<std::string>(js::to_string(to)),
                store_.list_pull_requests());
        } catch (const worker::WorkspaceError& error) {
            throw js::ThrownError(error.name(), error.what(), error.code());
        }
    }
    if (name.rfind("releaseService.", 0) == 0) {
        // The release API (release-service.mjs), on the same publication coordinator as the merges.
        const std::string_view method = name.substr(std::string_view("releaseService.").size());
        if (method != "listProjects" && method != "initialize" && method != "release" && method != "releaseState") {
            return std::nullopt;
        }
        std::lock_guard lock(calls_);
        if (closed_) throw js::ThrownError("Error", "The review context is closed.");
        merge::ReleaseServiceOptions options;
        options.list_repositories = [this] { return store_.list_repositories(); };
        options.get_repository = [this](const std::string& repository) { return store_.get_repository(Json(repository)); };
        options.list_pull_requests = [this] { return store_.list_pull_requests(); };
        options.state_path = store_.path();
        options.coordinator = &coordination_->publications;
        options.env = options_.env;
        options.cwd = options_.cwd;
        merge::ReleaseService releases(std::move(options));
        const auto name_arg = [&] { return js::to_string(args.is_array() && !args.empty() ? &args[0] : nullptr); };
        const Json undefined(Json::value_t::discarded);
        const Json& second = args.is_array() && args.size() > 1 ? args[1] : undefined;
        try {
            if (method == "listProjects") return releases.list_projects();
            if (method == "initialize") return releases.initialize(name_arg(), second);
            if (method == "release") return releases.release(name_arg(), second);
            return releases.release_state(name_arg());
        } catch (const worker::WorkspaceError& error) {
            throw js::ThrownError(error.name(), error.what(), error.code());
        }
    }
    for (const auto& [call_name, invoke] : calls) {
        if (call_name != name) continue;
        std::lock_guard lock(calls_);
        if (closed_) throw js::ThrownError("Error", "The review context is closed.");
        try {
            return invoke(*service_, args);
        } catch (const js::ThrownError&) {
            throw;
        } catch (const worker::WorkspaceError& error) {
            throw js::ThrownError(error.name(), error.what(), error.code());
        }
    }
    return std::nullopt;
}

Json ReviewContext::merge(const std::string& id, const Json& options, merge::MergeProgress& progress) {
    std::lock_guard lock(calls_);
    if (closed_) throw js::ThrownError("Error", "The review context is closed.");
    try {
        return service_->merge_pull_request(id, options, &progress);
    } catch (const worker::WorkspaceError& error) {
        throw js::ThrownError(error.name(), error.what(), error.code());
    }
}

} // namespace revisor::service
