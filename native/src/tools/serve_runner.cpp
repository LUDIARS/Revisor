// Domain: service-bootstrap
#include "tools/serve_runner.hpp"

#include "common/failure_code.hpp"
#include "common/js_date.hpp"
#include "common/js_ops.hpp"
#include "common/numbers.hpp"

#include "chain/review_chains.hpp"
#include "cli/catalog.hpp"
#include "cli/config_store.hpp"
#include "cli/context.hpp"
#include "cli/file_lock.hpp"
#include "cli/service_link_config.hpp"
#include "cli/service_versions.hpp"
#include "server/http_server.hpp"
#include "server/request_handler.hpp"
#include "server/store_services.hpp"
#include "server/ui_pages.hpp"
#include "server/worker_event_relay.hpp"
#include "quiz/quiz_service.hpp"
#include "quiz/quiz_store.hpp"
#include "service/pull_request_diffs.hpp"
#include "service/review_lanes.hpp"
#include "store/event_feed.hpp"
#include "store/job_store.hpp"
#include "store/retention.hpp"
#include "store/revisor_db.hpp"
#include "store/state_store.hpp"
#include "worker/concordia_notices.hpp"
#include "worker/review_worker.hpp"
#include "worker/workspace.hpp"
#include "worker/worker_spawn.hpp"
#include "wire/basis_source.hpp"
#include "wire/link_host.hpp"
#include "wire/state_http.hpp"

#include "lapilli/crypto.hpp"
#include "lapilli/json.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#ifndef REVISOR_PACKAGE_VERSION
#define REVISOR_PACKAGE_VERSION ""
#endif

namespace revisor::tools {
namespace {

using lapilli::Json;
using namespace std::chrono_literals;

std::atomic<bool> g_stop_requested{false};
extern "C" void on_stop_signal(int) { g_stop_requested.store(true); }

void log_line(const std::string& line) {
    static std::mutex mutex;
    std::lock_guard lock(mutex);
    std::cout << line << '\n' << std::flush;
}

/**
 * startRetentionSchedule: a sweep a minute after start and then every 6 hours, at most 20
 * batches of old blobs moved per sweep, no VACUUM, and a failed sweep is retried next time.
 */
class RetentionSchedule {
public:
    static constexpr std::chrono::milliseconds kInterval = std::chrono::hours(6);
    static constexpr std::chrono::milliseconds kInitialDelay = std::chrono::minutes(1);
    static constexpr long long kMaxConvertBatches = 20;

    RetentionSchedule(cli::Env env, std::string path, std::string jobs_path, store::DbTarget target)
        : env_(std::move(env)), path_(std::move(path)), jobs_path_(std::move(jobs_path)), target_(std::move(target)),
          thread_([this] { run(); }) {}

    ~RetentionSchedule() { stop(); }

    void stop() {
        {
            std::lock_guard lock(mutex_);
            stopped_ = true;
        }
        wake_.notify_all();
        if (thread_.joinable()) thread_.join();
        db_.reset();
    }

private:
    void run() {
        auto next = std::chrono::steady_clock::now() + kInitialDelay;
        std::unique_lock lock(mutex_);
        while (!stopped_) {
            if (wake_.wait_until(lock, next, [this] { return stopped_; })) break;
            lock.unlock();
            sweep();
            lock.lock();
            next = std::chrono::steady_clock::now() + kInterval;
        }
    }

    void sweep() {
        try {
            if (!prepared_) {
                store::prepare_state_for_retention(env_, path_, target_);
                prepared_ = true;
            }
            if (!db_) db_ = store::open_revisor_db(path_, target_);
            const double now_ms = static_cast<double>(js::now_millis());
            const Json result = store::apply_retention(*db_, now_ms, js::iso_now, kMaxConvertBatches);
            // rotateIdleWorkerLog: only while no worker holds the presence lock.
            bool rotated = false;
            if (!cli::is_lock_held(jobs_path_ + ".worker")) {
                rotated = store::rotate_worker_log(jobs_path_ + ".worker.log", now_ms).rotated;
            }
            log_line("Revisor retention: " + store::describe_retention_result(result)
                     + " workerLogRotated=" + (rotated ? "true" : "false"));
        } catch (const std::exception& error) {
            log_line(std::string("Revisor retention failed: ") + error.what());
        }
    }

    cli::Env env_;
    std::string path_;
    std::string jobs_path_;
    store::DbTarget target_;
    std::unique_ptr<store::Db> db_;
    bool prepared_ = false;
    std::mutex mutex_;
    std::condition_variable wake_;
    bool stopped_ = false;
    std::thread thread_;
};

/** The sockets of the pages, joined to the ledger of the chains. */
class ScreenSockets {
public:
    explicit ScreenSockets(chain::ReviewChains& chains) : chains_(chains) {}

    void attach(server::HttpServer* http) {
        const std::lock_guard lock(mutex_);
        http_ = http;
    }
    server::WebSocketHandler handler() {
        return {[this](std::uint64_t id) { open(id); },
                [this](std::uint64_t id, const std::string& text) {
                    if (const auto screen = screen_of(id)) chains_.message(*screen, text);
                },
                [this](std::uint64_t id) {
                    if (const auto screen = screen_of(id)) chains_.disconnect(*screen);
                    const std::lock_guard lock(mutex_);
                    screens_.erase(id);
                }};
    }

private:
    void open(std::uint64_t id) {
        const std::uint64_t screen = chains_.connect({[this, id](const std::string& message) { send(id, message); }, [this, id] { end(id); }});
        const std::lock_guard lock(mutex_);
        screens_[id] = screen;
    }
    std::optional<std::uint64_t> screen_of(std::uint64_t id) {
        const std::lock_guard lock(mutex_);
        const auto found = screens_.find(id);
        return found == screens_.end() ? std::nullopt : std::optional(found->second);
    }
    void send(std::uint64_t id, const std::string& message) {
        const std::lock_guard lock(mutex_);
        if (http_ != nullptr) http_->send(id, message);
    }
    void end(std::uint64_t id) {
        const std::lock_guard lock(mutex_);
        if (http_ != nullptr) http_->end(id);
    }

    chain::ReviewChains& chains_;
    /** Taken inside the ledger's lock, never around a call of the ledger. */
    std::mutex mutex_;
    std::map<std::uint64_t, std::uint64_t> screens_;
    server::HttpServer* http_ = nullptr;
};

/** The PR event fan-out (PrEventStream): store events go to every open /v1/pr-events socket. */
class EventFanOut {
public:
    void attach(server::HttpServer* http) {
        std::lock_guard lock(mutex_);
        http_ = http;
    }
    void publish(const Json& event) {
        std::lock_guard lock(mutex_);
        // A disconnected UI must never make a successful state write fail.
        try {
            if (http_ != nullptr) http_->broadcast(lapilli::json::stringify(event));
        } catch (...) {
        }
    }

private:
    std::mutex mutex_;
    server::HttpServer* http_ = nullptr;
};

Json argument(const Json& args, std::size_t index) {
    return args.is_array() && index < args.size() ? args[index] : Json(Json::value_t::discarded);
}

server::JsonAnswer answer_of(portus::ChainHttpAnswer answer) { return {answer.status, std::move(answer.body)}; }

/** GET /v1/service-versions: { services, cwd, repositories } with the release state of this server. */
Json collect_versions(service::ReviewLanes& context, const Json& args) {
    const Json input = argument(args, 0);
    std::vector<std::string> selectors;
    for (const Json& service : input.at("services")) selectors.push_back(js::to_string(&service));
    return cli::collect_service_versions(selectors, input.at("cwd").get<std::string>(), input.at("repositories"),
                                         [&context](const std::string& repository) {
                                             return context.call("releaseService.releaseState", Json::array({repository}))
                                                 .value_or(Json());
                                         });
}

std::optional<int> parse_port(const std::vector<std::string>& args) {
    for (std::size_t index = 0; index < args.size(); ++index) {
        if (args[index] == "--port" && index + 1 < args.size()) {
            const std::string& text = args[index + 1];
            std::size_t used = 0;
            const int port = js::parse_leading_integer<int>(text, &used).value_or(0);
            if (used != text.size() || port < 1 || port > 65535) {
                throw std::runtime_error("Revisor port must be an integer from 1 to 65535.");
            }
            return port;
        }
        throw std::runtime_error("Unknown serve option '" + args[index] + "'.");
    }
    return std::nullopt;
}

/** What the reads of other programs answer from. Everything named outlives them. */
struct StateReads {
    wire::ReadSources reads;
    std::function<wire::StateMark()> mark;
};

StateReads state_reads(const cli::Env& env, server::StoreServices& services, chain::ReviewChains& chains) {
    const auto basis = std::make_shared<wire::BasisSource>(wire::BasisSource::Sources{
        .settings = [env] { return cli::config::read_settings(env); },
        .records_version = [&services] { return services.list_version(); },
        .repositories = [&services] { return services.call("localPrService.store.listRepositories", Json::array()); },
    });
    StateReads out;
    out.reads.pull_requests = [&services](const std::function<void(const Json&)>& reader) { services.read_pull_requests(reader); };
    out.reads.pull_request = [&services](const std::string& id) { return services.call("localPrService.getPullRequest", Json::array({id})); };
    out.reads.review_chain = [&chains](const std::string& id) { return chains.current(id); };
    out.reads.basis_in_force = [basis] { return basis->in_force(); };
    out.reads.repositories = [&services] { return services.call("localPrService.listRepositories", Json::array()); };
    out.mark = [basis] { return basis->mark(); };
    return out;
}

/** Opens the link between services when `revisor config service-link` was set, and leaves it shut otherwise. */
std::unique_ptr<wire::LinkHost> open_service_link(std::optional<cli::ServiceLinkConfig> config, const cli::Env& env, const std::string& state_path,
                                                  const std::string& cwd, server::StoreServices& services, service::ReviewLanes& context,
                                                  StateReads state) {
    if (!config) return nullptr;
    wire::LinkHostOptions options;
    options.config = *std::move(config);
    options.state_path = state_path;
    options.target = store::resolve_db_target(env);
    options.reads = std::move(state.reads);
    options.state_mark = std::move(state.mark);
    options.merges.pull_request = options.reads.pull_request;
    options.merges.merging = [&context](const std::string& id) { return context.merging(id); };
    options.merges.merge = [&context](const std::string& id, const Json& merge_options, merge::MergeProgress& progress) {
        return context.merge(id, merge_options, progress);
    };
    options.reviews.pull_request = options.reads.pull_request;
    options.reviews.fast_lane = [env] {
        const Json settings = cli::config::read_settings(env);
        const Json* slots = js::get(&settings, "fastLaneSlots");
        if (js::nullish(slots) || js::to_number(slots) < 1) throw js::ThrownError("Error", "No lane is kept free for it.", failure_code::fast_lane_unavailable);
    };
    options.reviews.admit = [&services, fast_lane = options.reviews.fast_lane](const Json& submission) {
        const Json repository = services.call("localPrService.getRepository", Json::array({submission["repository"]}));
        if (!js::truthy(&repository)) throw js::ThrownError("Error", "The repository is not registered.", failure_code::repository_not_found);
        const Json* base = js::get(&submission, "baseRef");
        if (!js::nullish(base) && !js::strict_equals(base, js::get(&repository, "baseRef"))) {
            throw js::ThrownError("Error", "The base is not the registered one.", failure_code::base_mismatch);
        }
        if (js::equals(js::get(&submission, "reviewLane"), "fast")) fast_lane();
    };
    options.reviews.submit = [&context](const Json& submission) {
        return context.call("localPrService.submitPullRequest", Json::array({submission})).value_or(Json());
    };
    options.reviews.retry = [&context](const std::string& id, const Json& retry_options) {
        return context.call("localPrService.retryPullRequest", Json::array({id, retry_options})).value_or(Json());
    };
    options.queries.repository = [&services](const std::string& id) -> Json {
        for (const Json& repository : services.call("localPrService.store.listRepositories", Json::array())) {
            if (js::equals(js::get(&repository, "id"), id) || js::equals(js::get(&repository, "repository"), id)) return repository;
        }
        return nullptr;
    };
    options.queries.changes = [&context](const Json& repository, const std::optional<std::string>& from, const std::optional<std::string>& to) {
        Json input = {{"repository", repository}, {"from", nullptr}, {"to", nullptr}};
        if (from) input["from"] = *from;
        if (to) input["to"] = *to;
        return context.call("collectRepositoryChanges", Json::array({input})).value_or(Json());
    };
    options.queries.versions = [&services, &context, cwd](const std::string& service) {
        const Json input = {{"services", Json::array({service})}, {"cwd", cwd},
                            {"repositories", services.call("localPrService.store.listRepositories", Json::array())}};
        return collect_versions(context, Json::array({input})).at(0);
    };
    options.writes.promote = [&context](const std::string& id, const std::optional<std::string>& session_id) {
        Json promotion = {{"sessionId", nullptr}};
        if (session_id) promotion["sessionId"] = *session_id;
        return context.call("localPrService.promotePullRequest", Json::array({id, promotion})).value_or(Json());
    };
    options.writes.close = [&context](const std::string& id, const std::string& reason) {
        return context.call("localPrService.closePullRequest", Json::array({id, Json{{"reason", reason}}})).value_or(Json());
    };
    options.writes.record_verification = [&services](const std::string& id, const Json& verification) {
        return services.call("localPrService.recordExternalVerification", Json::array({id, verification}));
    };
    options.log = log_line;
    // Only for servers that run side by side in a test; both names are the services' codes otherwise.
    options.local_name = env.get("REVISOR_SERVICE_LINK_NAME").value_or("");
    options.cernere_local_name = env.get("REVISOR_SERVICE_LINK_CERNERE_NAME").value_or("");
    auto link = std::make_unique<wire::LinkHost>(std::move(options));
    log_line("Revisor service link: open on this machine; own key sha256 " + link->key_sha256());
    return link;
}

} // namespace

int run_serve(const std::vector<std::string>& args) {
    try {
        store::declare_process_db_role(store::DbRole::server);
        // applyMergeRepositoriesRootSetting at startup: the workers inherit the variable.
        cli::config::apply_merge_repositories_root_setting(cli::config::read_settings(cli::Env::current()));
        const cli::Env env = cli::Env::current();
        const std::string cwd = std::filesystem::current_path().string();
        const std::optional<int> requested = parse_port(args);
        std::optional<cli::ServiceLinkConfig> link_config = cli::read_service_link_config(env);
        const int port = requested ? *requested : cli::catalog::resolve_managed_service_port(cwd, env);

        EventFanOut events;
        store::LocalPrStoreOptions state_options;
        state_options.on_event = [&events](const Json& event) { events.publish(event); };
        store::LocalPrStore state(env, std::move(state_options));
        store::JobStore jobs(env);
        state.ready();
        // The write calls go through review contexts on their own connections, as createReviewContext
        // gives startRevisor its LocalPrService; the server never runs a review itself.
        service::ReviewContextOptions context_options;
        context_options.env = env;
        context_options.cwd = cwd;
        context_options.on_event = [&events](const Json& event) { events.publish(event); };
        context_options.on_worker_error = [](const std::exception& error) {
            std::cerr << "Revisor could not start a review worker: " << error.what() << "\n" << std::flush;
        };
        service::ReviewLanes context(std::move(context_options));
        // Quizzes live in their own DB; generation runs on the auxiliary model inside this process.
        server::StoreServices* services_ref = nullptr;
        quiz::QuizStore quiz_store(quiz::QuizStoreOptions{quiz::resolve_quiz_db_path(env), {}, {}});
        quiz::QuizServiceOptions quiz_options;
        quiz_options.store = &quiz_store;
        quiz_options.list_repositories = [&services_ref] {
            return services_ref->call("localPrService.store.listRepositories", Json::array());
        };
        quiz_options.get_repository = [&services_ref](const std::string& repository) {
            Json args = Json::array();
            args.push_back(repository);
            return services_ref->call("localPrService.getRepository", args);
        };
        quiz_options.list_pull_requests = [&services_ref] {
            return services_ref->call("localPrService.store.listPullRequests", Json::array());
        };
        quiz_options.log = [](const std::string& event, const Json& fields) {
            std::cerr << "Revisor quiz " << event << ": " << lapilli::json::stringify(fields) << '\n' << std::flush;
        };
        auto quiz_service = std::make_unique<quiz::QuizService>(std::move(quiz_options));
        service::PullRequestDiffs pull_request_diffs({
            [&services_ref](const Json& id) { return services_ref->call("localPrService.getPullRequest", Json::array({id})); },
            [&services_ref](const Json& repository) {
                return services_ref->call("localPrService.getRepository", Json::array({repository}));
            },
            {},
        });
        server::StoreServicesOptions services_options{env, {}, {}, {}, {"quizService", "pullRequestDiffs"}};
        services_options.write_calls = [&context, &quiz_service, &pull_request_diffs](std::string_view name,
                                                                 const Json& args) -> std::optional<Json> {
            if (name.rfind("quizService.", 0) == 0) {
                try {
                    return quiz_service->call(name, args);
                } catch (const quiz::QuizRequestError& error) {
                    server::ServiceError failure("QuizRequestError", error.what());
                    failure.status = error.status();
                    throw failure;
                }
            }
            // The two reads that wait on other processes (health probes, git) stay outside the store's lock.
            if (name == "collectServiceVersions") return collect_versions(context, args);
            if (name == "pullRequestDiffs.files") return pull_request_diffs.files(argument(args, 0));
            if (name == "pullRequestDiffs.fileDiff") return pull_request_diffs.file_diff(argument(args, 0), argument(args, 1));
            return context.call(name, args);
        };
        server::StoreServices services(state, jobs, std::move(services_options));
        services_ref = &services;

        // The reviews the pages follow as chains. The worker writes how they go; its presence lock tells whether one is left.
        store::JobStore chain_jobs(env);
        chain::ReviewChainsOptions chain_options;
        chain_options.state_path = state.path();
        chain_options.target = store::resolve_db_target(env);
        chain_options.start_review = [&context](const std::string& id, const Json& retry_options) {
            return context.call("localPrService.retryPullRequest", Json::array({id, retry_options})).value_or(Json());
        };
        chain_options.is_over = [&chain_jobs](const std::string& job_id) {
            if (cli::is_lock_held(worker::worker_presence_path(chain_jobs.path()))) return false;
            const Json job = chain_jobs.get(job_id);
            const Json* status = js::get(&job, "status");
            return !js::equals(status, "queued") && !js::equals(status, "running");
        };
        chain_options.log = log_line;
        chain::ReviewChains chains(std::move(chain_options));

        ScreenSockets screens(chains);
        StateReads state_sources = state_reads(env, services, chains);
        wire::StateHttp state_http({.reads = state_sources.reads, .state_mark = state_sources.mark, .log = log_line});

        server::RequestHandlerOptions options;
        options.chains.start_review = [&chains](const std::string& id, const std::string& body) { return answer_of(chains.start(id, body)); };
        options.chains.read = [&chains](std::string_view chain, std::string_view call, std::string_view query) {
            return answer_of(chains.read(chain, call, query));
        };
        options.chains.cancel = [&chains](std::string_view chain, std::string_view call, const std::string& body) {
            return answer_of(chains.cancel(chain, call, body));
        };
        options.chains.current = [&chains](const std::string& local_pr_id) { return chains.current(local_pr_id); };
        options.state = state_http.port();
        options.env = env;
        options.cwd = cwd;
        options.session_token = lapilli::crypto::base64url_encode(lapilli::crypto::random_bytes(24));
        options.manifest_version = REVISOR_PACKAGE_VERSION;
        options.render_page = [](std::string_view pathname, const std::string& token) {
            return server::render_embedded_page(pathname, token);
        };
        server::RequestRouter router(services, std::move(options));

        server::HttpServerOptions server_options;
        server_options.port = static_cast<std::uint16_t>(port);
        server_options.sockets = screens.handler();
        server::HttpServer http(
            server_options, [&router](server::HttpRequest& request) { return router.handle(request); },
            [&router](const server::HttpRequest& request) { return router.upgrade(request); });
        const std::uint16_t bound = http.listen();
        events.attach(&http);
        screens.attach(&http);
        http.start();
        // What the review worker writes reaches the pages from here: it is another process.
        store::EventFeed worker_events(state.path(), store::resolve_db_target(env));
        server::WorkerEventRelay relay(worker_events, [&events](const Json& event) { events.publish(event); }, log_line);
        RetentionSchedule retention(env, state.path(), jobs.path(), store::resolve_db_target(env));

        // The notices for Concordia, the worker's included, leave from here until it has taken each.
        worker::NoticeOutbox outbox(state.path(), store::resolve_db_target(env));
        worker::NoticeSenderDeps sender_deps;
        sender_deps.outbox = &outbox;
        sender_deps.token = [env] { return cli::config::optional_concordia_notice_token(env); };
        sender_deps.base_url = [cwd] {
            const Json enabled(true);
            return worker::optional_concordia_url(cwd, &enabled);
        };
        sender_deps.post = worker::default_hub_post();
        sender_deps.log = log_line;
        worker::NoticeSender sender(std::move(sender_deps));
        worker::NoticeSchedule notices(sender);
        if (!cli::config::has_concordia_notice_token(env)) {
            log_line("Revisor writes no notices for Concordia: no key is configured (revisor config concordia-notice-token set --stdin).");
        }

        const std::unique_ptr<wire::LinkHost> link = open_service_link(std::move(link_config), env, state.path(), cwd, services, context, std::move(state_sources));

        std::signal(SIGINT, on_stop_signal);
        std::signal(SIGTERM, on_stop_signal);
        std::cout << "Revisor: http://127.0.0.1:" << bound << "/\n" << std::flush;
        // Picking up interrupted reviews and merge-ready Test OK PRs happens when the worker
        // starts and ends; the server only wakes it when work may be left over.
        try {
            worker::EnsureWorkerOptions wake;
            wake.jobs_path = jobs.path();
            wake.cwd = cwd;
            wake.env = env.list();
            const worker::EnsureWorkerResult woke = worker::ensure_review_worker(wake);
            if (!woke.started && !woke.reason.empty())
                std::cout << "Revisor did not start a review worker: " << woke.reason << '\n' << std::flush;
        } catch (const std::exception& error) {
            std::cout << "Revisor did not start a review worker: " << error.what() << '\n' << std::flush;
        }
        // An unreadable registered checkout used to surface only when a merge of that repository was
        // tried. Name every one at start; a failure of the check itself never stops the server.
        try {
            const Json access = worker::inspect_registered_repositories(
                state.list_repositories(),
                [](const std::string& root, const std::vector<std::string>& git_args) { return worker::git(root, git_args); });
            for (const Json& failure : worker::unreachable_repositories(access))
                std::cerr << "Revisor cannot read a registered checkout: "
                          << worker::format_repository_access_failure(failure) << '\n';
        } catch (const std::exception& error) {
            std::cerr << "Revisor could not check registered checkouts: " << error.what() << '\n';
        }
        while (!g_stop_requested.load()) std::this_thread::sleep_for(200ms);

        if (link) link->stop();
        notices.stop();
        retention.stop();
        relay.stop();
        events.attach(nullptr);
        chains.stop();
        state_http.close();
        screens.attach(nullptr);
        http.stop();
        http.wait();
        // A generation still running ends with the process, as Node's does; its quiz is settled as
        // interrupted by the next start's recovery. Its thread still uses the stores, so the process
        // leaves without unwinding them (SQLite's journal keeps every committed write).
        if (quiz_service->running()) {
            std::cout << std::flush;
            std::cerr << std::flush;
            std::_Exit(0);
        }
        quiz_service.reset();
        jobs.close();
        state.close();
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "Error: " << error.what() << '\n';
        return 1;
    }
}

} // namespace revisor::tools
