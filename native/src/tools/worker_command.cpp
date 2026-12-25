// Domain: review-queue-scheduling
#include "tools/worker_command.hpp"

#include "cli/config_store.hpp"
#include "cli/context.hpp"
#include "cli/file_lock.hpp"
#include "cli/service_log.hpp"
#include "common/js_ops.hpp"
#include "lapilli/fs.hpp"
#include "lapilli/process.hpp"
#include "store/db_port.hpp"
#include "store/event_feed.hpp"
#include "store/job_store.hpp"
#include "store/revisor_db.hpp"
#include "store/state_store.hpp"
#include "service/review_context.hpp"
#include "worker/review_worker.hpp"
#include "worker/stage_child.hpp"

#include <sqlite3.h>

#include <filesystem>
#include <iostream>
#include <optional>

namespace revisor::tools {

namespace {

using lapilli::Json;

constexpr const char* kRoleEnv = "REVISOR_DB_ROLE";
constexpr const char* kReadyFileEnv = "REVISOR_WORKER_READY_FILE";

Json describe_store_error(const std::exception_ptr& error) {
    try {
        std::rethrow_exception(error);
    } catch (const store::SqliteError& sqlite) {
        Json kind = Json::object();
        kind["errorName"] = "Error";
        kind["errorCode"] = "ERR_SQLITE_ERROR";
        kind["sqliteCode"] = sqlite.code();
        kind["sqliteError"] = sqlite3_errstr(sqlite.code());
        return kind;
    } catch (...) {
        return worker::describe_queue_read_error(error);
    }
}

} // namespace

int run_worker_command(const std::vector<std::string>& args) {
    if (!args.empty()) {
        std::cerr << "usage: revisor-native run-worker\n";
        return 2;
    }
    try {
        const cli::Env env = cli::Env::current();
        // dbRoleForCommand: only a worker the server started touches the state DB.
        if (env.get(kRoleEnv).value_or("") != "worker") {
            std::cerr << "Error: revisor run-worker は Revisor サーバが起動します。手で起動しないでください。"
                         "審査を進めるには、サーバが動いている状態で revisor pr submit / revisor pr retry を使います。\n";
            return 1;
        }
        cli::config::apply_merge_repositories_root_setting(cli::config::read_settings(env));
        return drain_review_queue(cli::Env::current(), false);
    } catch (const std::exception& error) {
        std::cerr << "Error: " << error.what() << '\n';
        return 1;
    }
}

int drain_review_queue(const cli::Env& env, bool quiet) {
    try {
        store::declare_process_db_role(store::DbRole::worker);
        const std::string cwd = std::filesystem::current_path().string();
        const Json settings = cli::config::read_settings(env);

        // The server tells the pages what this process changes (server/worker_event_relay.hpp).
        std::optional<store::EventFeed> changes;
        if (!quiet) changes.emplace(store::resolve_state_anchor_path(env), store::resolve_db_target(env));

        // createReviewContext: the worker's reporter goes on to the auto-merge when a review lands.
        service::ReviewContextOptions context_options;
        context_options.env = env;
        context_options.cwd = cwd;
        context_options.quiet = quiet;
        if (changes) context_options.on_event = [&changes](const Json& event) { changes->publish(event); };
        service::ReviewContext context(std::move(context_options));
        store::LocalPrStore& state = context.store();
        store::JobStore& jobs = context.jobs();
        state.ready();
        jobs.ready();
        const std::string jobs_path = jobs.path();
        worker::LocalPrReporter& reporter = context.reporter();

        worker::ReviewWorkerDeps deps;
        deps.reporter = &reporter;
        deps.runner = worker::default_runner_deps(cwd);
        deps.jobs.claim_next = [&jobs](const std::string& lane) {
            const Json value(lane);
            return jobs.claim_next(&value);
        };
        deps.jobs.state = [&jobs] { return jobs.state(); };
        deps.jobs.settle = [&jobs](const Json& id, const std::string& status, const Json& error) {
            jobs.settle(id, Json(status), error);
        };
        deps.jobs.reclaim_abandoned = [&jobs] {
            const store::ReclaimOutcome outcome = jobs.reclaim_abandoned();
            Json out = Json::object();
            out["requeued"] = outcome.requeued;
            out["exhausted"] = outcome.exhausted;
            return out;
        };
        deps.preparer.load = [&context](const Json& request) { return context.service().queued_review_source(request); };
        deps.preparer.prepare = [&context](const Json& request, const Json& source) {
            return context.service().prepare_queued_review(request, source).conflict;
        };
        const Json* worker_count = js::get(&settings, "workerCount");
        deps.worker_count = worker_count != nullptr && worker_count->is_number() ? worker_count->get<int>() : 1;
        const Json* fast = js::get(&settings, "fastLaneSlots");
        deps.fast_lane_slots = fast != nullptr ? *fast : Json();
        deps.launcher_for = [cwd](const std::string&) {
            worker::ChildStageOptions options;
            options.cwd = cwd;
            return worker::child_stage_launcher(options);
        };
        deps.acquire_presence = [jobs_path] {
            return cli::try_acquire_lock(worker::worker_presence_path(jobs_path), "review-worker");
        };
        deps.write_state = [jobs_path](const Json& value) { worker::write_worker_state(jobs_path, value); };
        deps.clear_state = [jobs_path] { worker::clear_worker_state(jobs_path); };
        deps.signal_ready = [&env] {
            const auto path = env.get(kReadyFileEnv);
            if (!path || path->empty()) return;
            try {
                lapilli::fs::write_file_atomic(lapilli::fs::from_utf8(*path), "ready\n", false);
            } catch (const lapilli::fs::FsError& error) {
                // The server stops waiting on its own; the log tells why.
                std::cerr << error.what() << "\n";
            }
        };
        deps.log = [](const std::string& line) { std::cout << line << "\n" << std::flush; };
        deps.log_event = [&env](const std::string& event, const Json& detail, const std::string& level) {
            cli::service_log(env, std::cerr, event, detail, level);
        };
        deps.describe_error = describe_store_error;
        deps.recover_interrupted_reviews = [&context] { return context.service().recover_interrupted_reviews(); };
        deps.sweep_auto_merge = [&context, quiet] {
            // The shadow run merges nothing.
            return quiet ? Json::object() : context.service().sweep_auto_merge();
        };
        const worker::ReviewWorkerOutcome outcome = worker::run_review_worker(std::move(deps));
        context.close();
        std::cout << (outcome.skipped ? std::string("Revisor worker: another worker is already draining the queue.\n")
                                      : "Revisor worker: " + std::to_string(outcome.ran) + " review(s) completed.\n")
                  << std::flush;
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "Error: " << error.what() << '\n';
        return 1;
    }
}

} // namespace revisor::tools
