// Domain: runtime-execution
// Runs an Augur execution plan (plan_executor.hpp, spec/feature/plan-execution.md).
#include "worker/plan_executor.hpp"

#include "cli/git.hpp"
#include "common/js_date.hpp"
#include "common/node_process.hpp"

#include "lapilli/crypto.hpp"
#include "lapilli/fs.hpp"
#include "lapilli/process.hpp"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

namespace revisor::worker {
namespace {

namespace stdfs = std::filesystem;
using Clock = std::chrono::steady_clock;

const char* const OUTCOME_SCHEMA = "revisor.node-outcome/1";
const long long DEFAULT_TIMEOUT_MS = 600000;
const long long DEFAULT_STOP_GRACE_MS = 10000;

std::string host_arch() {
#if defined(__x86_64__) || defined(_M_X64)
    return "x64";
#elif defined(__aarch64__) || defined(_M_ARM64)
    return "arm64";
#elif defined(__i386__) || defined(_M_IX86)
    return "ia32";
#else
    return "unknown";
#endif
}

const Json* member_of(const Json& object, const char* key) {
    if (!object.is_object()) return nullptr;
    const auto found = object.find(key);
    return found == object.end() ? nullptr : &*found;
}

std::string string_member(const Json& object, const char* key) {
    const Json* value = member_of(object, key);
    return value != nullptr && value->is_string() ? value->get<std::string>() : std::string();
}

long long integer_member(const Json& object, const char* key, long long fallback) {
    const Json* value = member_of(object, key);
    if (value == nullptr || !value->is_number()) return fallback;
    const double number = value->get<double>();
    return number > 0 ? static_cast<long long>(number) : fallback;
}

/** The strings of an argv array, each `{nodeRunId}` replaced. nullopt when it is not a non-empty array of strings. */
std::optional<std::vector<std::string>> argv_of(const Json* value, const std::string& node_run_id) {
    if (value == nullptr || !value->is_array() || value->empty()) return std::nullopt;
    std::vector<std::string> out;
    for (const Json& item : *value) {
        if (!item.is_string()) return std::nullopt;
        std::string text = item.get<std::string>();
        const std::string token = "{nodeRunId}";
        for (std::size_t at = text.find(token); at != std::string::npos; at = text.find(token, at + node_run_id.size()))
            text.replace(at, token.size(), node_run_id);
        out.push_back(std::move(text));
    }
    return out;
}

/** A node id that is safe as a file name in the outcome directory. */
bool safe_file_name(const std::string& name) {
    if (name.empty() || name.front() == '.' || name.size() > 200) return false;
    return std::all_of(name.begin(), name.end(), [](unsigned char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.';
    });
}

/** launch.cwd inside the worktree, or nullopt when it leaves it or is not a directory. */
std::optional<stdfs::path> resolve_cwd(const stdfs::path& worktree, const std::string& cwd) {
    std::error_code error;
    const stdfs::path resolved = stdfs::weakly_canonical(worktree / (cwd.empty() ? "." : cwd), error);
    if (error) return std::nullopt;
    const stdfs::path relative = resolved.lexically_relative(worktree);
    if (relative.empty() || relative.is_absolute()) return std::nullopt;
    if (*relative.begin() == "..") return std::nullopt;
    if (!stdfs::is_directory(resolved, error)) return std::nullopt;
    return resolved;
}

/** Only the names launch.envAllow lists, and never an AUGUR_ variable. */
EnvList allowed_environment(const Json& launch, const EnvList& source) {
    EnvList out;
    const Json* allow = member_of(launch, "envAllow");
    if (allow == nullptr || !allow->is_array()) return out;
    for (const Json& item : *allow) {
        if (!item.is_string()) continue;
        const std::string name = item.get<std::string>();
        if (name.rfind("AUGUR_", 0) == 0) continue;
        if (lapilli::process::env_get(out, name)) continue;
        if (const auto value = lapilli::process::env_get(source, name)) out.emplace_back(name, *value);
    }
    return out;
}

struct Record {
    std::string node_run_id;
    bool launched = false;
    bool written = false;
    std::string started_at;
    std::string finished_at;
    long long started_ms = 0;
    long long finished_ms = 0;
    std::string detail;
    /** Set to end the node's process tree. */
    std::atomic<bool> kill{false};
    std::atomic<bool> ended{false};
    bool stop_requested = false;
};

struct Run {
    Run(const PlanRunOptions& run_options, stdfs::path run_worktree, stdfs::path run_outcomes, EnvList environment,
        PlanScheduler& run_scheduler)
        : options(run_options), worktree(std::move(run_worktree)), outcomes(std::move(run_outcomes)),
          source_environment(std::move(environment)), scheduler(run_scheduler) {}

    const PlanRunOptions& options;
    stdfs::path worktree;
    stdfs::path outcomes;
    EnvList source_environment;
    PlanScheduler& scheduler;
    Clock::time_point began = Clock::now();
    std::mutex mutex;
    std::condition_variable changed;
    std::mutex tree_mutex;
    std::map<std::string, std::unique_ptr<Record>> records;
    std::vector<std::thread> threads;
    int live = 0;
    int peak = 0;
    Json timeline = Json::array();
    std::string last_verdict;
    std::string last_reason_class;

    [[nodiscard]] long long elapsed_ms() const {
        return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - began).count();
    }
};

const PlanNode& plan_node(const Run& run, const std::string& node_id) {
    for (const PlanNode& node : run.scheduler.plan().nodes)
        if (node.id == node_id) return node;
    throw std::logic_error("plan executor: unknown node " + node_id);
}

Json outcome_head(const Run& run, const PlanNode& node, const Record& record, const std::string& termination,
                  std::optional<int> exit_code) {
    Json out = Json::object();
    out["schema"] = OUTCOME_SCHEMA;
    out["executionPlanId"] = run.scheduler.plan().execution_plan_id;
    out["planDigest"] = run.scheduler.plan().plan_digest;
    out["nodeId"] = node.id;
    out["nodeRunId"] = record.node_run_id;
    out["generation"] = run.options.generation;
    out["termination"] = termination;
    if (termination == "exited" && exit_code) out["exitCode"] = *exit_code;
    else out["exitCode"] = nullptr;
    return out;
}

} // namespace

Json outcome_environment(const PlanNode& node) {
    Json environment = Json::object();
    environment["os"] = node_process::platform();
    environment["arch"] = host_arch();
    if (const Json* wanted = member_of(node.raw, "environment")) {
        const std::string profile = string_member(*wanted, "profile");
        if (!profile.empty()) environment["profile"] = profile;
    }
    return environment;
}

namespace {

void write_outcome(const Run& run, const std::string& node_id, const Json& outcome) {
    lapilli::fs::write_file_atomic(run.outcomes / (node_id + ".json"), lapilli::json::stringify(outcome, 2) + "\n");
}

Json stream_entry(const Run& run, const std::string& file_name, const std::string& bytes) {
    lapilli::fs::write_file(run.outcomes / file_name, bytes);
    Json entry = Json::object();
    entry["file"] = file_name;
    entry["sha256"] = lapilli::crypto::sha256_hex(bytes);
    entry["size"] = bytes.size();
    return entry;
}

/** Appends to the timeline when the verdict or the class of its reason changed. Caller holds the mutex. */
void note_prediction(Run& run) {
    const PlanPrediction prediction = run.scheduler.prediction();
    const std::string reason_class = prediction_reason_class(prediction.reason);
    if (prediction.verdict == run.last_verdict && reason_class == run.last_reason_class) return;
    run.last_verdict = prediction.verdict;
    run.last_reason_class = reason_class;
    Json entry = Json::object();
    entry["atMs"] = run.elapsed_ms();
    entry["prediction"] = prediction.verdict;
    entry["reason"] = prediction.reason;
    run.timeline.push_back(entry);
}

/** Writes the outcome of every node the scheduler ended without a launch. Caller holds the mutex. */
void note_unlaunched(Run& run) {
    for (const PlanNodeView& view : run.scheduler.nodes()) {
        if (view.state != PlanNodeState::terminal) continue;
        Record& record = *run.records.at(view.id);
        if (record.launched || record.written) continue;
        record.written = true;
        record.started_ms = record.finished_ms = run.elapsed_ms();
        record.started_at = record.finished_at = js::iso_now();
        const PlanNode& node = plan_node(run, view.id);
        Json outcome = outcome_head(run, node, record, view.termination, std::nullopt);
        if (view.termination == "not_started") outcome["blockedBy"] = view.blocked_by;
        outcome["startedAt"] = record.started_at;
        outcome["finishedAt"] = record.finished_at;
        outcome["environment"] = outcome_environment(node);
        write_outcome(run, view.id, outcome);
    }
}

std::string tree_hash_locked(Run& run) {
    std::lock_guard<std::mutex> guard(run.tree_mutex);
    return worktree_tree_hash(run.worktree);
}

/** One node from launch to its outcome file. Runs on its own thread. */
void execute_node(Run& run, const PlanNode& node) {
    Record& record = *run.records.at(node.id);
    const Json launch = member_of(node.raw, "launch") != nullptr ? *member_of(node.raw, "launch") : Json::object();
    std::string termination = "launch_failed";
    std::optional<int> exit_code;
    std::string tree_start;
    std::string tree_end;
    lapilli::process::Result result;
    bool ran = false;

    const auto argv = argv_of(member_of(launch, "argv"), record.node_run_id);
    const auto cwd = resolve_cwd(run.worktree, string_member(launch, "cwd"));
    if (!argv) {
        record.detail = "launch.argv must be a non-empty array of strings";
    } else if (!cwd) {
        record.detail = "launch.cwd leaves the worktree or is not a directory";
    } else {
        try {
            tree_start = tree_hash_locked(run);
            if (!run.options.expected_tree.empty() && node.role != "cleanup" &&
                (tree_start != run.options.expected_tree ||
                 cli::git(lapilli::fs::to_utf8(run.worktree), {"rev-parse", "--verify", "HEAD"}) != run.options.expected_head))
                record.detail = "checkout changed before launch";
        } catch (const std::exception& error) {
            record.detail = std::string("tree hash before the node: ") + error.what();
        }
    }

    if (run.options.stop_requested && record.detail.empty() && record.kill.load()) record.detail = "cancelled before launch";
    if (record.detail.empty()) {
        {
            std::lock_guard<std::mutex> guard(run.mutex);
            run.scheduler.on_started(node.id);
            record.launched = true;
            record.started_ms = run.elapsed_ms();
            record.started_at = js::iso_now();
            run.live += 1;
            run.peak = std::max(run.peak, run.live);
        }
        lapilli::process::Spec spec;
        spec.argv = *argv;
        spec.cwd = *cwd;
        spec.env_mode = lapilli::process::EnvMode::replace;
        spec.env = allowed_environment(launch, run.source_environment);
        spec.timeout = std::chrono::milliseconds(integer_member(launch, "timeoutMs", DEFAULT_TIMEOUT_MS));
        spec.max_stdout = run.options.max_output_bytes;
        spec.max_stderr = run.options.max_output_bytes;
        result = lapilli::process::run(spec, &record.kill);
        record.ended = true;
        ran = !result.spawn_error;
        if (result.spawn_error) {
            record.detail = result.spawn_error->message;
        } else {
            try {
                tree_end = tree_hash_locked(run);
            } catch (const std::exception& error) {
                record.detail = std::string("tree hash after the node: ") + error.what();
            }
        }
    }

    bool stop_requested = false;
    {
        std::lock_guard<std::mutex> guard(run.mutex);
        stop_requested = record.stop_requested;
    }
    if (ran) {
        const std::string stop_mode = string_member(member_of(launch, "stop") != nullptr ? *member_of(launch, "stop") : Json::object(), "mode");
        if (result.timed_out) termination = "timed_out";
        else if (result.output_overflow) termination = "output_overflow";
        else if (result.cancelled || (stop_requested && stop_mode == "command")) termination = "cancelled";
        else {
            termination = "exited";
            // Ended by a signal this run did not send: the shell's 128 + signal.
            exit_code = result.exit_code >= 0 ? result.exit_code : 128 + result.signal;
        }
    }

    Json outcome = outcome_head(run, node, record, termination, exit_code);
    const std::string finished_at = js::iso_now();
    outcome["startedAt"] = record.launched ? record.started_at : finished_at;
    outcome["finishedAt"] = finished_at;
    if (ran) {
        outcome["treeHashAtStart"] = tree_start;
        outcome["treeHashAtEnd"] = tree_end;
    }
    outcome["environment"] = outcome_environment(node);
    std::string write_error;
    try {
        if (ran) {
            outcome["stdout"] = stream_entry(run, node.id + ".stdout", result.out);
            outcome["stderr"] = stream_entry(run, node.id + ".stderr", result.err);
        }
        write_outcome(run, node.id, outcome);
    } catch (const std::exception& error) {
        write_error = error.what();
    }

    std::lock_guard<std::mutex> guard(run.mutex);
    if (!write_error.empty()) record.detail = "outcome files: " + write_error;
    if (record.launched) run.live -= 1;
    else record.started_at = finished_at;
    record.finished_at = finished_at;
    record.finished_ms = run.elapsed_ms();
    if (!record.launched) record.started_ms = record.finished_ms;
    record.written = true;
    record.ended = true;
    run.scheduler.on_finished(node.id, termination, exit_code);
    run.changed.notify_all();
}

/** Asks one running node to stop, as its launch.stop says. Caller holds the mutex. */
void request_stop(Run& run, const std::string& node_id) {
    Record& record = *run.records.at(node_id);
    if (record.stop_requested) return;
    record.stop_requested = true;
    const PlanNode& node = plan_node(run, node_id);
    const Json launch = member_of(node.raw, "launch") != nullptr ? *member_of(node.raw, "launch") : Json::object();
    const Json stop = member_of(launch, "stop") != nullptr ? *member_of(launch, "stop") : Json::object();
    const std::string mode = string_member(stop, "mode");
    if (mode == "none") return; // it runs to its own time limit
    const auto stop_argv = argv_of(member_of(stop, "argv"), record.node_run_id);
    if (mode != "command" || !stop_argv) {
        record.kill = true; // kill-tree, and the fallback of every unknown mode
        return;
    }
    const long long grace_ms = integer_member(stop, "graceMs", DEFAULT_STOP_GRACE_MS);
    const auto cwd = resolve_cwd(run.worktree, string_member(launch, "cwd"));
    lapilli::process::Spec spec;
    spec.argv = *stop_argv;
    if (cwd) spec.cwd = *cwd;
    spec.env_mode = lapilli::process::EnvMode::replace;
    spec.env = allowed_environment(launch, run.source_environment);
    spec.timeout = std::chrono::milliseconds(grace_ms);
    spec.capture_stdout = false;
    spec.stderr_tail_only = true;
    Record* target = &record;
    run.threads.emplace_back([spec, grace_ms, target] {
        const Clock::time_point deadline = Clock::now() + std::chrono::milliseconds(grace_ms);
        lapilli::process::run(spec);
        while (!target->ended && Clock::now() < deadline) std::this_thread::sleep_for(std::chrono::milliseconds(10));
        target->kill = true;
    });
}

} // namespace

std::string worktree_tree_hash(const stdfs::path& worktree) {
    const std::string cwd = worktree.string();
    const cli::GitRun located = cli::run_git(cwd, {"rev-parse", "--git-path", "index"});
    if (!located.ok) throw std::runtime_error("git rev-parse --git-path index failed: " + located.stderr_text);
    std::string index_text = located.stdout_text;
    while (!index_text.empty() && (index_text.back() == '\n' || index_text.back() == '\r')) index_text.pop_back();
    stdfs::path index_path = stdfs::path(index_text);
    if (index_path.is_relative()) index_path = worktree / index_path;

    const stdfs::path copy = stdfs::temp_directory_path() / ("revisor-plan-index-" + lapilli::crypto::random_hex(12));
    struct Remove {
        stdfs::path path;
        ~Remove() {
            std::error_code ignored;
            stdfs::remove(path, ignored);
            stdfs::remove(stdfs::path(path.string() + ".lock"), ignored);
        }
    } remove{copy};
    std::error_code error;
    if (stdfs::exists(index_path, error)) {
        stdfs::copy_file(index_path, copy, stdfs::copy_options::overwrite_existing, error);
        if (error) throw std::runtime_error("copying the git index failed: " + error.message());
    }
    const lapilli::process::EnvList env{{"GIT_INDEX_FILE", copy.string()}};
    const cli::GitRun added = cli::run_git(cwd, {"add", "-A"}, std::chrono::minutes(5), std::nullopt, &env);
    if (!added.ok) throw std::runtime_error("git add -A on the index copy failed: " + added.stderr_text);
    const cli::GitRun written = cli::run_git(cwd, {"write-tree"}, std::chrono::minutes(2), std::nullopt, &env);
    if (!written.ok) throw std::runtime_error("git write-tree failed: " + written.stderr_text);
    std::string hash = written.stdout_text;
    while (!hash.empty() && (hash.back() == '\n' || hash.back() == '\r' || hash.back() == ' ')) hash.pop_back();
    if (hash.empty()) throw std::runtime_error("git write-tree printed no tree");
    return hash;
}

Json run_execution_plan(const Json& plan, const PlanRunOptions& options) {
    ParsedPlan parsed = parse_execution_plan(plan);
    for (const PlanNode& node : parsed.nodes)
        if (!safe_file_name(node.id)) throw PlanError("plan_invalid", "node id " + node.id + " cannot name an outcome file");

    std::error_code error;
    const stdfs::path worktree = stdfs::canonical(options.worktree, error);
    if (error || !stdfs::is_directory(worktree)) throw std::runtime_error("worktree is not a directory: " + options.worktree.string());
    stdfs::create_directories(options.outcomes, error);
    if (error) throw std::runtime_error("cannot create the outcome directory: " + options.outcomes.string());

    InProcessLeaseTable own_leases;
    LeaseTable& leases = options.leases != nullptr ? *options.leases : own_leases;
    PlanScheduler scheduler(std::move(parsed), options.capacity, leases);

    Run run(options, worktree, stdfs::absolute(options.outcomes),
            options.environment ? *options.environment : lapilli::process::current_environment(), scheduler);
    for (const PlanNode& node : scheduler.plan().nodes) {
        auto record = std::make_unique<Record>();
        record->node_run_id = "nr_" + lapilli::crypto::random_hex(8);
        run.records[node.id] = std::move(record);
    }
    const std::string started_at = js::iso_now();

    {
        std::unique_lock<std::mutex> lock(run.mutex);
        note_prediction(run);
        while (true) {
            if (!scheduler.cancelled()) {
                try {
                    if ((options.cancel != nullptr && options.cancel->load()) ||
                        (options.stop_requested && options.stop_requested(scheduler))) scheduler.cancel();
                } catch (const std::exception&) {
                    scheduler.cancel(); // Lost the generation fence. Drain children before returning.
                }
            }
            for (const std::string& node_id : scheduler.nodes_to_stop()) request_stop(run, node_id);
            const std::vector<std::string> starting = scheduler.start_candidates();
            for (const std::string& node_id : starting) {
                const PlanNode* node = &plan_node(run, node_id);
                run.threads.emplace_back([&run, node] { execute_node(run, *node); });
            }
            note_unlaunched(run);
            note_prediction(run);
            if (scheduler.done()) break;
            if (starting.empty() && scheduler.stalled() && leases.local_only()) {
                // Every ready node waits for a lease that nothing running will give back.
                scheduler.fail_stalled();
                continue;
            }
            run.changed.wait_for(lock, std::chrono::milliseconds(50));
        }
    }
    for (std::thread& thread : run.threads)
        if (thread.joinable()) thread.join();

    Json summary = Json::object();
    summary["executionPlanId"] = scheduler.plan().execution_plan_id;
    summary["planDigest"] = scheduler.plan().plan_digest;
    summary["generation"] = options.generation;
    Json capacity = Json::object();
    capacity["maxParallel"] = scheduler.capacity().max_parallel;
    capacity["cpu"] = scheduler.capacity().cpu > 0 ? Json(scheduler.capacity().cpu) : Json(nullptr);
    capacity["ramMb"] = scheduler.capacity().ram_mb > 0 ? Json(scheduler.capacity().ram_mb) : Json(nullptr);
    summary["capacity"] = capacity;
    summary["startedAt"] = started_at;
    summary["finishedAt"] = js::iso_now();
    summary["wallMs"] = run.elapsed_ms();
    summary["peakParallel"] = run.peak;
    summary["cancelled"] = scheduler.cancelled();
    Json nodes = Json::array();
    for (const PlanNodeView& view : scheduler.nodes()) {
        const Record& record = *run.records.at(view.id);
        long long ready_ms = 0;
        for (const std::string& needed : scheduler.prerequisites(view.id))
            ready_ms = std::max(ready_ms, run.records.at(needed)->finished_ms);
        Json entry = Json::object();
        entry["nodeId"] = view.id;
        entry["order"] = view.order;
        entry["role"] = view.role;
        entry["predictability"] = view.predictability;
        entry["termination"] = view.termination;
        entry["exitCode"] = view.exit_code ? Json(*view.exit_code) : Json(nullptr);
        if (!view.blocked_by.empty()) entry["blockedBy"] = view.blocked_by;
        entry["startedAtMs"] = record.started_ms;
        entry["finishedAtMs"] = record.finished_ms;
        entry["waitedMs"] = record.launched ? std::max<long long>(0, record.started_ms - ready_ms) : 0;
        if (!record.detail.empty()) entry["detail"] = record.detail;
        nodes.push_back(entry);
    }
    summary["nodes"] = nodes;
    summary["predictionTimeline"] = run.timeline;
    return summary;
}

} // namespace revisor::worker
