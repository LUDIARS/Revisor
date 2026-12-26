// Domain: review-queue-scheduling
#include "worker/review_worker.hpp"

#include "cli/file_lock.hpp"
#include "common/js_json.hpp"
#include "common/js_ops.hpp"
#include "common/js_value.hpp"
#include "common/node_process.hpp"
#include "lapilli/fs.hpp"

#include <filesystem>
#include <fstream>
#include <sstream>

namespace revisor::worker {

namespace stdfs = std::filesystem;

namespace {

const Json* member(const Json* object, const char* key) { return js::get(object, key); }

std::size_t array_size(const Json* value) { return value != nullptr && value->is_array() ? value->size() : 0; }

double number_or_zero(const Json* value) { return value != nullptr && value->is_number() ? value->get<double>() : 0; }

std::string count_text(const Json* value) {
    const double number = number_or_zero(value);
    std::ostringstream out;
    out << number;
    return out.str();
}

/** { ...job, key: value }. */
Json with_field(const Json& job, const char* key, const Json& value) {
    Json out = js::spread_copy(job);
    out[key] = value;
    return out;
}

} // namespace

// ---- worker-state.mjs ----

std::string worker_state_path(const std::string& jobs_path) { return jobs_path + ".workers.json"; }
std::string worker_presence_path(const std::string& jobs_path) { return jobs_path + ".worker"; }
std::string worker_log_path(const std::string& jobs_path) { return jobs_path + ".worker.log"; }

void write_worker_state(const std::string& jobs_path, const Json& state) {
    const std::string path = worker_state_path(jobs_path);
    try {
        Json record = state.is_object() ? js::spread_copy(state) : Json::object();
        record["pid"] = node_process::pid();
        lapilli::fs::write_file_atomic(lapilli::fs::from_utf8(path), lapilli::json::stringify(record), false);
    } catch (...) {
        // Display only: a failed write never stops a review.
    }
}

void clear_worker_state(const std::string& jobs_path) {
    const std::string path = worker_state_path(jobs_path);
    try {
        // A successor can publish its state after this worker released the presence lock, so
        // only the state this process wrote is removed.
        std::ifstream in(lapilli::fs::from_utf8(path), std::ios::binary);
        if (!in) return;
        std::stringstream text;
        text << in.rdbuf();
        in.close();
        const Json state = js::parse_json(text.str());
        const Json* pid = member(&state, "pid");
        if (pid != nullptr && pid->is_number() && pid->get<double>() == static_cast<double>(node_process::pid())) {
            std::error_code error;
            stdfs::remove(lapilli::fs::from_utf8(path), error);
        }
    } catch (...) {
        // A state file that cannot be removed is discarded by its readers as stale.
    }
}

Json read_worker_state(const std::string& jobs_path) {
    Json empty = Json::object();
    empty["queues"] = Json::array();
    if (!cli::is_lock_held(worker_presence_path(jobs_path))) return empty;
    std::ifstream in(lapilli::fs::from_utf8(worker_state_path(jobs_path)), std::ios::binary);
    if (!in) return empty;
    try {
        std::stringstream text;
        text << in.rdbuf();
        const Json parsed = js::parse_json(text.str());
        const Json* queues = member(&parsed, "queues");
        if (queues == nullptr || !queues->is_array()) return empty;
        Json out = Json::object();
        out["queues"] = *queues;
        return out;
    } catch (...) {
        return empty;
    }
}

// ---- worker-command.mjs ----

ReviewWorkerOutcome run_review_worker(ReviewWorkerDeps deps) {
    if (deps.reporter == nullptr) throw std::invalid_argument("The review worker needs a reporter.");
    const auto log = deps.log ? deps.log : [](const std::string&) {};
    const auto signal_ready = deps.signal_ready ? deps.signal_ready : [] {};
    const auto write_state = deps.write_state ? deps.write_state : [](const Json&) {};
    const auto clear_state = deps.clear_state ? deps.clear_state : [] {};
    std::recursive_mutex store_lock;
    const auto locked = [&store_lock](auto&& call) {
        std::lock_guard<std::recursive_mutex> guard(store_lock);
        return call();
    };
    LocalPrReporter& reporter = *deps.reporter;

    std::function<void()> release = deps.acquire_presence();
    if (!release) {
        // A worker that is already running drains the same queue; a second one has nothing to do.
        signal_ready();
        ReviewWorkerOutcome outcome;
        outcome.skipped = true;
        return outcome;
    }
    std::unique_ptr<ReviewStageWorkers> stage_workers;
    int ran = 0;
    const auto finish = [&] {
        if (stage_workers) stage_workers->close();
        clear_state();
        if (release) {
            release();
            release = nullptr;
        }
    };
    try {
        // The server runs no reviews, so the pool state lives only here: publish it on every change.
        ReviewStageWorkersOptions pools;
        pools.size = deps.worker_count;
        pools.fast_lane_slots = deps.fast_lane_slots;
        pools.launcher_for = deps.launcher_for;
        pools.on_state_change = write_state;
        pools.log = deps.log_event;
        stage_workers = std::make_unique<ReviewStageWorkers>(std::move(pools));
        write_state(stage_workers->state());

        RunnerDeps runner = deps.runner;
        ReviewStageWorkers* workers = stage_workers.get();
        runner.schedule_work = [workers](const Json& work, const Json& options, const ProgressCall& on_progress) {
            StageRunOptions run_options;
            const Json* priority = member(&options, "priority");
            if (priority != nullptr && priority->is_number()) run_options.priority = priority->get<int>();
            run_options.review_lane = js::equals(member(&options, "reviewLane"), "fast") ? "fast" : "standard";
            run_options.on_progress = on_progress;
            return workers->run(work, run_options);
        };
        // A short-lived worker can die mid-review: each passed stage is written as a checkpoint so
        // the next worker runs only the stages that are left (spec/feature/crash-recovery.md).
        runner.on_review_stage_completed = [&](const Json& checkpoint) {
            locked([&] { reporter.review_stage_completed(checkpoint); });
        };
        runner.on_review_stage_started = [&](const Json& checkpoint) {
            locked([&] { reporter.review_stage_started(checkpoint); });
        };
        runner.on_review_ci_started = [&](const Json& checkpoint) {
            locked([&] { reporter.review_ci_started(checkpoint); });
        };
        runner.on_review_ci_result = [&](const Json& checkpoint) {
            locked([&] { reporter.review_ci_result(checkpoint); });
        };
        runner.on_review_step = [&](const Json& checkpoint) { locked([&] { reporter.review_step(checkpoint); }); };
        runner.on_narrative_reconciled = [&](const Json& record) {
            Json narrative = js::spread_copy(record);
            const Json local_pr_id = record.is_object() && record.contains("localPrId") ? record["localPrId"] : Json();
            js::erase_key(narrative, "localPrId");
            locked([&] { reporter.narrative_reconciled(local_pr_id, narrative); });
        };
        // Ready only once the presence lock is held and the pools exist.
        signal_ready();

        const Json reclaimed = locked([&] { return deps.jobs.reclaim_abandoned(); });
        const std::size_t requeued = array_size(member(&reclaimed, "requeued"));
        const std::size_t exhausted = array_size(member(&reclaimed, "exhausted"));
        if (requeued > 0 || exhausted > 0) {
            log("Revisor worker reclaimed abandoned jobs: requeued=" + std::to_string(requeued)
                + " exhausted=" + std::to_string(exhausted));
        }
        if (exhausted > 0) {
            for (const Json& job : reclaimed["exhausted"]) {
                const Json* error = member(&job, "error");
                locked([&] { reporter.failed(with_field(job, "error", error != nullptr ? *error : Json())); });
            }
        }
        if (deps.recover_interrupted_reviews) {
            const Json recovered = locked([&] { return deps.recover_interrupted_reviews(); });
            log("Revisor worker recovered interrupted reviews: recovered="
                + std::to_string(array_size(member(&recovered, "recovered")))
                + " failed=" + std::to_string(array_size(member(&recovered, "failed"))));
        }

        const auto run_one = [&](const Json& job) {
            const Json id = job.contains("id") ? job["id"] : Json();
            try {
                locked([&] { reporter.running(job); });
                Json request = job.contains("request") ? job["request"] : Json();
                // Every checkpoint names its job: the reporter drops what another review of the same PR says.
                if (request.is_object()) request["jobId"] = id;
                if (deps.preparer.load && deps.preparer.prepare) {
                    const Json source = locked([&] { return deps.preparer.load(request); });
                    if (const std::optional<std::string> conflict = deps.preparer.prepare(request, source)) {
                        locked([&] { deps.jobs.settle(id, "completed", Json()); });
                        locked([&] { reporter.conflicted(job, *conflict); });
                        return;
                    }
                }
                const Json result = deps.run_pr(runner, request);
                locked([&] { deps.jobs.settle(id, "completed", Json()); });
                locked([&] { reporter.completed(with_field(job, "result", result)); });
            } catch (const std::exception& error) {
                const std::string message = error.what();
                locked([&] { deps.jobs.settle(id, "failed", Json(message)); });
                // A reporter failure does not take the other jobs down: this job's end is recorded.
                try {
                    locked([&] { reporter.failed(with_field(job, "error", Json(message))); });
                } catch (...) {
                }
            }
        };

        for (;;) {
            DrainOptions drain;
            drain.jobs.claim_next = [&](const std::string& lane) {
                return locked([&] { return deps.jobs.claim_next(lane); });
            };
            drain.jobs.state = [&] { return locked([&] { return deps.jobs.state(); }); };
            drain.concurrency = deps.worker_count;
            drain.reservation = deps.fast_lane_slots;
            drain.run = run_one;
            drain.queue_check_interval = deps.queue_check_interval;
            drain.queue_read_policy = deps.queue_read_policy;
            drain.log_event = deps.log_event;
            drain.describe_error = deps.describe_error;
            const DrainOutcome drained = drain_review_jobs(drain);
            ran += drained.ran;
            // Instead of a 60-second sweep: a Test OK that can now be squashed is picked up right
            // after someone finished a review.
            if (deps.sweep_auto_merge) {
                const Json summary = locked([&] { return deps.sweep_auto_merge(); });
                if (number_or_zero(member(&summary, "merged")) > 0 || number_or_zero(member(&summary, "failed")) > 0) {
                    log("Revisor auto-merge sweep: merged=" + count_text(member(&summary, "merged"))
                        + " failed=" + count_text(member(&summary, "failed")));
                }
            }
            // A job submitted between the last claim and the release sees a live worker and starts
            // none: release first, then look at the queue again.
            release();
            release = nullptr;
            const Json queued_state = locked([&] { return deps.jobs.state(); });
            ReviewWorkerOutcome outcome;
            outcome.ran = ran;
            if (number_or_zero(member(&queued_state, "queued")) == 0) {
                finish();
                return outcome;
            }
            bool runnable_standard = false;
            if (const Json* jobs = member(&queued_state, "jobs"); jobs != nullptr && jobs->is_array()) {
                for (const Json& job : *jobs) {
                    const Json* lane = js::coalesce(member(&job, "reviewLane"), member(member(&job, "request"), "reviewLane"));
                    if (js::equals(member(&job, "status"), "queued") && !js::equals(lane, "fast")) {
                        runnable_standard = true;
                    }
                }
            }
            if (drained.held_fast > 0 && !runnable_standard) {
                log("Revisor worker held " + std::to_string(drained.held_fast)
                    + " fast-lane job(s): no fast-lane slot is configured.");
                outcome.held_fast = drained.held_fast;
                finish();
                return outcome;
            }
            release = deps.acquire_presence();
            if (!release) {
                finish();
                return outcome;
            }
        }
    } catch (...) {
        finish();
        throw;
    }
}

} // namespace revisor::worker
