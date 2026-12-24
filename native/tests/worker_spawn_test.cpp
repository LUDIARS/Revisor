// Domain: review-queue-scheduling
// Waking the review worker (stage 5d): the cases of test/worker-spawn.test.mjs,
// test/persistent-queue.test.mjs and test/repository-access.test.mjs.
#include "cli/context.hpp"
#include "cli/file_lock.hpp"
#include "store/job_store.hpp"
#include "store/revisor_db.hpp"
#include "worker/review_worker.hpp"
#include "worker/worker_spawn.hpp"

#include "lapilli/fs.hpp"
#include "lapilli/process.hpp"
#include "lapilli/test/check.hpp"

#include <chrono>
#include <optional>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

using namespace revisor::worker;
using lapilli::Json;
using namespace std::chrono_literals;
namespace stdfs = std::filesystem;

namespace {

struct TempDir {
    stdfs::path path;
    TempDir() {
        path = stdfs::temp_directory_path() / ("revisor-spawn-test-" + revisor::cli::new_random_uuid());
        stdfs::create_directories(path);
    }
    ~TempDir() {
        std::error_code ignored;
        stdfs::remove_all(path, ignored);
    }
    [[nodiscard]] std::string text(const std::string& name = "") const {
        const std::u8string value = (name.empty() ? path : path / name).u8string();
        return std::string(value.begin(), value.end());
    }
};

std::string env_value(const EnvList& env, const std::string& name) {
    for (const auto& entry : env)
        if (entry.first == name) return entry.second;
    return "<missing>";
}

std::string message_of(const std::function<void()>& run) {
    try {
        run();
    } catch (const std::exception& error) {
        return error.what();
    }
    return "";
}

std::string read_file(const std::string& path) {
    std::ifstream in(lapilli::fs::from_utf8(path), std::ios::binary);
    std::ostringstream out;
    out << in.rdbuf();
    return out.str();
}

} // namespace

LAPILLI_TEST("the worker gets its own credentials back and the worker role") {
    const EnvList env = {{"PATH", "/bin"},
                         {"REVISOR_DATABASE_URL", "postgres://example.invalid/revisor"},
                         {"OTHER_DATABASE_URL", "postgres://example.invalid/other"},
                         {"PGPASSWORD", "x"},
                         {"REVISOR_DB_ROLE", "server"}};
    const EnvList out = worker_spawn_environment(env);
    LAPILLI_CHECK_EQ(env_value(out, "PATH"), std::string("/bin"));
    LAPILLI_CHECK_EQ(env_value(out, "REVISOR_DATABASE_URL"), std::string("postgres://example.invalid/revisor"));
    LAPILLI_CHECK_EQ(env_value(out, "OTHER_DATABASE_URL"), std::string("<missing>"));
    LAPILLI_CHECK_EQ(env_value(out, "PGPASSWORD"), std::string("<missing>"));
    LAPILLI_CHECK_EQ(env_value(out, "REVISOR_DB_ROLE"), std::string("worker"));
}

LAPILLI_TEST("does not start a second worker while one holds the presence lock") {
    TempDir dir;
    const std::string jobs_path = dir.text("revisor.jobs");
    const auto release = revisor::cli::try_acquire_lock(worker_presence_path(jobs_path), "review-worker");
    LAPILLI_CHECK(static_cast<bool>(release));
    EnsureWorkerOptions options;
    options.jobs_path = jobs_path;
    int spawned = 0;
    options.spawn = [&](const WorkerSpawnRequest&) {
        ++spawned;
        return SpawnedWorker{};
    };
    const EnsureWorkerResult result = ensure_review_worker(options);
    LAPILLI_CHECK(!result.started);
    LAPILLI_CHECK_EQ(result.reason, std::string("a review worker is already running"));
    LAPILLI_CHECK_EQ(spawned, 0);
    release();
}

LAPILLI_TEST("starts run-worker detached and returns once it reports ready") {
    TempDir dir;
    const std::string jobs_path = dir.text("revisor.jobs");
    EnsureWorkerOptions options;
    options.jobs_path = jobs_path;
    options.cwd = dir.text();
    options.env = {{"PATH", "/bin"}, {"REVISOR_DB_ROLE", "server"}};
    options.executable = "/opt/example/revisor-native";
    options.ready_dir = dir.text();
    WorkerSpawnRequest seen;
    bool released = false;
    std::string ready_file;
    options.spawn = [&](const WorkerSpawnRequest& request) {
        seen = request;
        ready_file = env_value(request.env, "REVISOR_WORKER_READY_FILE");
        std::thread([ready_file] {
            std::this_thread::sleep_for(30ms);
            std::ofstream(lapilli::fs::from_utf8(ready_file)) << "ready\n";
        }).detach();
        SpawnedWorker child;
        child.pid = 4242;
        child.exited = [](std::string&) { return false; };
        child.release = [&] { released = true; };
        return child;
    };
    const EnsureWorkerResult result = ensure_review_worker(options);
    LAPILLI_CHECK(result.started);
    LAPILLI_CHECK_EQ(result.pid, 4242LL);
    LAPILLI_CHECK(result.log_path.has_value());
    LAPILLI_CHECK_EQ(*result.log_path, jobs_path + ".worker.log");
    LAPILLI_CHECK_EQ(seen.executable, std::string("/opt/example/revisor-native"));
    LAPILLI_CHECK_EQ(seen.args.size(), std::size_t(1));
    LAPILLI_CHECK_EQ(seen.args[0], std::string("run-worker"));
    LAPILLI_CHECK_EQ(seen.cwd, dir.text());
    LAPILLI_CHECK_EQ(seen.log_path, jobs_path + ".worker.log");
    LAPILLI_CHECK_EQ(env_value(seen.env, "REVISOR_DB_ROLE"), std::string("worker"));
    LAPILLI_CHECK(released);
    LAPILLI_CHECK(!stdfs::exists(lapilli::fs::from_utf8(ready_file)));
#ifndef _WIN32
    const auto mode = stdfs::status(lapilli::fs::from_utf8(*result.log_path)).permissions();
    LAPILLI_CHECK((mode & (stdfs::perms::group_all | stdfs::perms::others_all)) == stdfs::perms::none);
#endif
}

LAPILLI_TEST("rejects when the worker exits before it is ready") {
    TempDir dir;
    EnsureWorkerOptions options;
    options.jobs_path = dir.text("revisor.jobs");
    options.executable = "/opt/example/revisor-native";
    options.spawn = [](const WorkerSpawnRequest&) {
        SpawnedWorker child;
        child.exited = [](std::string& how) {
            how = "1";
            return true;
        };
        return child;
    };
    LAPILLI_CHECK_EQ(message_of([&] { ensure_review_worker(options); }),
                     std::string("The review worker exited before starting (1)."));
}

LAPILLI_TEST("kills a worker that never reports ready") {
    TempDir dir;
    EnsureWorkerOptions options;
    options.jobs_path = dir.text("revisor.jobs");
    options.executable = "/opt/example/revisor-native";
    options.ready_timeout = 40ms;
    bool killed = false;
    options.spawn = [&](const WorkerSpawnRequest&) {
        SpawnedWorker child;
        child.exited = [](std::string&) { return false; };
        child.kill = [&] { killed = true; };
        return child;
    };
    LAPILLI_CHECK_EQ(message_of([&] { ensure_review_worker(options); }),
                     std::string("The review worker did not report readiness in time."));
    LAPILLI_CHECK(killed);
}

LAPILLI_TEST("a start that fails is reported as the spawn error") {
    TempDir dir;
    EnsureWorkerOptions options;
    options.jobs_path = dir.text("revisor.jobs");
    options.executable = dir.text("missing-revisor-native");
    const std::string message = message_of([&] { ensure_review_worker(options); });
    LAPILLI_CHECK(message.rfind("spawn " + dir.text("missing-revisor-native"), 0) == 0);
}

#ifndef _WIN32
LAPILLI_TEST("the real worker starts, drains an empty queue and ends") {
    const std::optional<std::string> binary_value =
        lapilli::process::env_get(lapilli::process::current_environment(), "REVISOR_NATIVE_BIN");
    if (!binary_value || binary_value->empty()) return;
    const std::string binary = *binary_value;
    TempDir dir;
    EnvList env = {{"PATH", "/usr/bin:/bin"}, {"HOME", dir.text()}, {"XDG_CONFIG_HOME", dir.text("config")}};
    const revisor::cli::Env store_env(worker_spawn_environment(env));
    std::string jobs_path;
    {
        revisor::store::declare_process_db_role(revisor::store::DbRole::server);
        revisor::store::JobStore jobs(store_env);
        jobs.ready();
        jobs_path = jobs.path();
        jobs.close();
    }
    EnsureWorkerOptions options;
    options.jobs_path = jobs_path;
    options.cwd = dir.text();
    options.env = env;
    options.executable = binary;
    const EnsureWorkerResult result = ensure_review_worker(options);
    LAPILLI_CHECK(result.started);
    LAPILLI_CHECK(result.pid > 0);
    LAPILLI_CHECK(result.log_path.has_value());
    const auto deadline = std::chrono::steady_clock::now() + 10s;
    std::string log;
    while (std::chrono::steady_clock::now() < deadline) {
        log = read_file(jobs_path + ".worker.log");
        if (log.find("review(s) completed") != std::string::npos) break;
        std::this_thread::sleep_for(20ms);
    }
    if (log.find("Revisor worker: 0 review(s) completed.") == std::string::npos)
        std::cerr << "worker log: " << log << '\n';
    LAPILLI_CHECK(log.find("Revisor worker: 0 review(s) completed.") != std::string::npos);
}
#endif

// ---- persistent-queue ----

LAPILLI_TEST("submitting records the job, reports it queued and wakes the worker") {
    TempDir dir;
    const EnvList env = {{"HOME", dir.text()}, {"XDG_CONFIG_HOME", dir.text("config")},
                         {"LOCALAPPDATA", dir.text("local")}, {"APPDATA", dir.text("roaming")},
                         {"USERPROFILE", dir.text()}};
    revisor::store::declare_process_db_role(revisor::store::DbRole::server);
    revisor::store::JobStore jobs{revisor::cli::Env(env)};
    std::map<std::string, Json> records;
    ReporterStore store;
    store.get_pull_request = [&](const Json& id) { return records[id.get<std::string>()]; };
    store.update_pull_request = [&](const Json& id, const Json& patch) {
        Json& record = records[id.get<std::string>()];
        if (!record.is_object()) record = Json::object();
        for (auto it = patch.begin(); it != patch.end(); ++it) record[it.key()] = it.value();
    };
    store.update_pull_request_with = [&](const Json& id, const std::function<Json(const Json&)>& create) {
        Json& record = records[id.get<std::string>()];
        const Json patch = create(record);
        for (auto it = patch.begin(); it != patch.end(); ++it) record[it.key()] = it.value();
        return record;
    };
    LocalPrReporter reporter(store, ReporterOptions{});
    std::vector<std::string> woken;
    std::vector<std::string> errors;
    PersistentQueueOptions options;
    options.jobs = &jobs;
    options.reporter = &reporter;
    options.start_worker = [&](const std::string& path) {
        woken.push_back(path);
        if (woken.size() == 2) throw std::runtime_error("cannot start");
    };
    options.on_worker_error = [&](const std::exception& error) { errors.emplace_back(error.what()); };
    PersistentReviewQueue queue(options);
    Json request = Json::object();
    request["repository"] = "example/repo";
    request["number"] = 3;
    request["headSha"] = std::string(40, 'a');
    request["localPrId"] = "local-3";
    const Json job = queue.submit(request);
    LAPILLI_CHECK_EQ(job["status"], Json("queued"));
    LAPILLI_CHECK_EQ(records["local-3"]["jobId"], job["id"]);
    LAPILLI_CHECK_EQ(records["local-3"]["checkStatus"], Json("queued"));
    LAPILLI_CHECK_EQ(woken.size(), std::size_t(1));
    LAPILLI_CHECK_EQ(woken[0], jobs.path());
    // The same head again: the queued job is reported again (repairing the state) and the wake
    // failure does not fail the submission.
    records["local-3"]["jobId"] = "stale";
    const Json again = queue.submit(request);
    LAPILLI_CHECK_EQ(again["id"], job["id"]);
    LAPILLI_CHECK_EQ(records["local-3"]["jobId"], job["id"]);
    LAPILLI_CHECK_EQ(errors.size(), std::size_t(1));
    LAPILLI_CHECK_EQ(errors[0], std::string("cannot start"));
    LAPILLI_CHECK_EQ(queue.state()["queued"], Json(1));
    jobs.close();
}

LAPILLI_TEST("the queue needs a lifecycle reporter") {
    PersistentQueueOptions options;
    LAPILLI_CHECK_EQ(message_of([&] { PersistentReviewQueue queue(options); }),
                     std::string("The persistent review queue requires a lifecycle reporter."));
}

// ---- repository-access ----

LAPILLI_TEST("names unreadable registered checkouts on one line each") {
    std::vector<std::vector<std::string>> calls;
    const GitCall git = [&](const std::string& root, const std::vector<std::string>& args) -> std::string {
        calls.push_back(args);
        if (root == "/srv/broken") throw std::runtime_error("git rev-parse failed: fatal: detected dubious ownership\n  in /srv/broken\n");
        return root + "/.git";
    };
    const Json repositories = Json::parse(R"([
      {"repository":"example/ok","rootPath":"/srv/ok"},
      {"repository":"example/broken","rootPath":"/srv/broken"},
      {"repository":"example/none","rootPath":null}
    ])");
    const Json results = inspect_registered_repositories(repositories, git);
    LAPILLI_CHECK_EQ(results.size(), std::size_t(3));
    LAPILLI_CHECK_EQ(results[0]["ok"], Json(true));
    LAPILLI_CHECK_EQ(results[0]["gitDir"], Json("/srv/ok/.git"));
    LAPILLI_CHECK_EQ(results[2]["reason"], Json("root_path is not registered."));
    LAPILLI_CHECK_EQ(calls.size(), std::size_t(2));
    LAPILLI_CHECK_EQ(calls[0][0], std::string("-c"));
    LAPILLI_CHECK(calls[0][1].rfind("safe.directory=", 0) == 0);
    LAPILLI_CHECK(calls[0][3].find("/.git") != std::string::npos);
    LAPILLI_CHECK_EQ(calls[0][4], std::string("rev-parse"));
    LAPILLI_CHECK_EQ(calls[0][5], std::string("--absolute-git-dir"));
    const std::vector<Json> failures = unreachable_repositories(results);
    LAPILLI_CHECK_EQ(failures.size(), std::size_t(2));
    LAPILLI_CHECK_EQ(format_repository_access_failure(failures[0]),
                     std::string("example/broken at /srv/broken: git rev-parse failed: fatal: detected dubious "
                                 "ownership in /srv/broken"));
    LAPILLI_CHECK_EQ(format_repository_access_failure(failures[1]),
                     std::string("example/none at (no path): root_path is not registered."));
    LAPILLI_CHECK_EQ(format_repository_access_failure(Json::object()),
                     std::string("(unregistered) at (no path): unknown error"));
}
