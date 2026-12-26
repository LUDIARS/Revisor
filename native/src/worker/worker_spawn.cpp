// Domain: review-queue-scheduling
#include "worker/worker_spawn.hpp"

#include "cli/file_lock.hpp"
#include "common/js_date.hpp"
#include "common/js_ops.hpp"
#include "common/js_value.hpp"
#include "common/node_path.hpp"
#include "common/node_process.hpp"
#include "store/retention.hpp"
#include "worker/registered_checks.hpp"
#include "worker/review_worker.hpp"
#include "worker/stage_child.hpp"

#include "lapilli/fs.hpp"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <filesystem>
#include <regex>
#include <stdexcept>
#include <system_error>
#include <thread>

namespace revisor::worker {

namespace stdfs = std::filesystem;

namespace {

constexpr const char* kRoleEnv = "REVISOR_DB_ROLE";
constexpr const char* kReadyFileEnv = "REVISOR_WORKER_READY_FILE";
/** WORKER_LOG_MAX_BYTES: the size at which the log is cut when it is opened again. */
constexpr double kWorkerLogMaxBytes = 8.0 * 1024 * 1024;

bool same_env_name(const std::string& left, const std::string& right) {
    if (!node_process::is_windows()) return left == right;
    return std::ranges::equal(left, right, [](char a, char b) {
        return std::toupper(static_cast<unsigned char>(a)) == std::toupper(static_cast<unsigned char>(b));
    });
}

/** Object spread: a later value replaces an earlier one of the same name. */
void put(EnvList& env, const std::string& name, const std::string& value) {
    for (auto& entry : env) {
        if (same_env_name(entry.first, name)) {
            entry.second = value;
            return;
        }
    }
    env.emplace_back(name, value);
}

std::string path_text(const stdfs::path& path) {
    const std::u8string text = path.u8string();
    return std::string(text.begin(), text.end());
}

stdfs::path new_ready_path(const std::string& directory) {
    const stdfs::path base = directory.empty() ? stdfs::temp_directory_path() : lapilli::fs::from_utf8(directory);
    return base / ("revisor-worker-ready-" + cli::new_random_uuid());
}

} // namespace

EnvList worker_spawn_environment(const EnvList& env) {
    EnvList out = without_db_credentials(env);
    for (const auto& entry : worker_credential_environment(env)) put(out, entry.first, entry.second);
    put(out, kRoleEnv, "worker");
    return out;
}

std::optional<std::string> prepare_worker_log(const std::string& jobs_path, double now_ms) {
    const std::string path = worker_log_path(jobs_path);
    try {
        store::rotate_worker_log(path, now_ms, 14, kWorkerLogMaxBytes);
        if (!open_private_log(path)) return std::nullopt;
        return path;
    } catch (...) {
        return std::nullopt;
    }
}

EnsureWorkerResult ensure_review_worker(const EnsureWorkerOptions& options) {
    EnsureWorkerResult result;
    // The started worker holds presence itself for its lifetime; taking it here would keep the
    // child from taking its own. Two starts in a race are harmless: claims are exclusive.
    if (cli::is_lock_held(worker_presence_path(options.jobs_path))) {
        result.reason = "a review worker is already running";
        return result;
    }
    const double now_ms = options.now ? options.now() : static_cast<double>(js::now_millis());
    const std::optional<std::string> log_path = prepare_worker_log(options.jobs_path, now_ms);
    const stdfs::path ready_path = new_ready_path(options.ready_dir);
    struct ReadyCleanup {
        stdfs::path path;
        ~ReadyCleanup() {
            std::error_code ignored;
            stdfs::remove(path, ignored);
        }
    } cleanup{ready_path};

    WorkerSpawnRequest request;
    request.executable = options.executable.empty() ? current_executable_path() : options.executable;
    request.args = {"run-worker"};
    request.cwd = options.cwd;
    request.env = worker_spawn_environment(options.env);
    put(request.env, kReadyFileEnv, path_text(ready_path));
    request.log_path = log_path.value_or("");
    const WorkerSpawner spawn = options.spawn ? options.spawn : WorkerSpawner(spawn_detached);
    SpawnedWorker child = spawn(request);

    const auto deadline = std::chrono::steady_clock::now() + options.ready_timeout;
    for (;;) {
        std::error_code error;
        if (stdfs::exists(ready_path, error)) break;
        std::string how;
        if (child.exited && child.exited(how)) {
            throw std::runtime_error("The review worker exited before starting (" + (how.empty() ? "unknown" : how)
                                     + ").");
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            if (child.kill) child.kill();
            if (child.release) child.release();
            throw std::runtime_error("The review worker did not report readiness in time.");
        }
        std::this_thread::sleep_for(options.ready_poll);
    }
    if (child.release) child.release();
    result.started = true;
    result.pid = child.pid;
    result.log_path = log_path;
    return result;
}

// ---- persistent-queue.mjs ----

PersistentReviewQueue::PersistentReviewQueue(PersistentQueueOptions options) : options_(std::move(options)) {
    if (options_.reporter == nullptr)
        js::throw_type_error("The persistent review queue requires a lifecycle reporter.");
    if (options_.jobs == nullptr) js::throw_type_error("The persistent review queue requires a job store.");
}

Json PersistentReviewQueue::submit(const Json& request, bool force) {
    const store::EnqueueOutcome outcome = options_.jobs->enqueue(request, force);
    // A submitter that died after enqueue and before the state recorded the job id: report the
    // queued job again to repair the state. A running job is never wound back to queued.
    if (outcome.created || js::equals(js::get(&outcome.job, "status"), "queued")) options_.reporter->queued(outcome.job);
    wake();
    return outcome.job;
}

Json PersistentReviewQueue::promote(const Json& local_pr_id) {
    Json job = options_.jobs->promote(local_pr_id);
    wake();
    return job;
}

Json PersistentReviewQueue::get(const Json& id) { return options_.jobs->get(id); }
Json PersistentReviewQueue::state() { return options_.jobs->state(); }

void PersistentReviewQueue::wake() {
    // A failed start never fails the submission: the job is recorded, and the next submission,
    // a manual run-worker or the sweep picks it up. KVS (the running worker's signal) is not ported.
    if (!options_.start_worker) return;
    try {
        options_.start_worker(options_.jobs->path());
    } catch (const std::exception& error) {
        if (options_.on_worker_error) options_.on_worker_error(error);
    } catch (...) {
        if (options_.on_worker_error) options_.on_worker_error(std::runtime_error("unknown error"));
    }
}

// ---- repository-access.mjs ----

namespace {

/** trustedSourceArgs: the command-scoped safe.directory the merge path also uses. */
std::vector<std::string> trusted_source_args(const std::string& root_path, const std::vector<std::string>& args) {
    std::string source = node_path::resolve({root_path});
    std::replace(source.begin(), source.end(), '\\', '/');
    std::vector<std::string> out;
    for (const std::string& path : {source, source + "/.git"}) {
        out.push_back("-c");
        out.push_back("safe.directory=" + path);
    }
    out.insert(out.end(), args.begin(), args.end());
    return out;
}

} // namespace

Json inspect_repository_access(const Json& repository, const GitCall& run_git) {
    Json record = Json::object();
    const Json* name = js::get(&repository, "repository");
    const Json* root = js::get(&repository, "rootPath");
    record["repository"] = name != nullptr ? *name : Json(nullptr);
    record["rootPath"] = root != nullptr ? *root : Json(nullptr);
    if (!js::truthy(root)) {
        record["ok"] = false;
        record["reason"] = "root_path is not registered.";
        return record;
    }
    const std::string root_path = js::to_string(root);
    try {
        const std::string git_dir = run_git(root_path, trusted_source_args(root_path, {"rev-parse", "--absolute-git-dir"}));
        record["ok"] = true;
        record["gitDir"] = git_dir;
    } catch (const std::exception& error) {
        record["ok"] = false;
        record["reason"] = std::string(error.what());
    }
    return record;
}

Json inspect_registered_repositories(const Json& repositories, const GitCall& run_git) {
    Json out = Json::array();
    if (!repositories.is_array()) return out;
    for (const Json& repository : repositories) out.push_back(inspect_repository_access(repository, run_git));
    return out;
}

std::vector<Json> unreachable_repositories(const Json& results) {
    std::vector<Json> out;
    if (!results.is_array()) return out;
    for (const Json& result : results)
        if (!js::truthy(js::get(&result, "ok"))) out.push_back(result);
    return out;
}

std::string format_repository_access_failure(const Json& result) {
    const Json* reason = js::get(&result, "reason");
    std::string text = js::nullish(reason) ? std::string("unknown error") : js::to_string(reason);
    // git failures come back on several lines: fold them into one, one line per checkout.
    text = std::regex_replace(text, std::regex("\\s+"), " ");
    const auto first = text.find_first_not_of(' ');
    const auto last = text.find_last_not_of(' ');
    text = first == std::string::npos ? "" : text.substr(first, last - first + 1);
    const Json* repository = js::get(&result, "repository");
    const Json* root_path = js::get(&result, "rootPath");
    return (js::nullish(repository) ? std::string("(unregistered)") : js::to_string(repository)) + " at "
           + (js::nullish(root_path) ? std::string("(no path)") : js::to_string(root_path)) + ": " + text;
}

} // namespace revisor::worker
