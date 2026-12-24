// Domain: review-queue-scheduling
#include "worker/review_scheduler.hpp"

#include "cli/config_store.hpp"
#include "cli/file_lock.hpp"
#include "common/js_json.hpp"
#include "common/js_ops.hpp"
#include "common/js_value.hpp"
#include "worker/review_tools.hpp"

#include <algorithm>
#include <cmath>
#include <iostream>

namespace revisor::worker {

namespace {

const Json* member(const Json* object, const char* key) { return js::get(object, key); }

long long system_now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch())
        .count();
}

std::string iso_now_text() {
    const auto now = std::chrono::system_clock::now();
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count();
    const std::time_t seconds = static_cast<std::time_t>(ms / 1000);
    std::tm utc{};
#ifdef _WIN32
    gmtime_s(&utc, &seconds);
#else
    gmtime_r(&seconds, &utc);
#endif
    char buffer[64];
    std::snprintf(buffer, sizeof buffer, "%04d-%02d-%02dT%02d:%02d:%02d.%03dZ", utc.tm_year + 1900, utc.tm_mon + 1,
                  utc.tm_mday, utc.tm_hour, utc.tm_min, utc.tm_sec, static_cast<int>(ms % 1000));
    return buffer;
}

void positive_number(double value, const char* name) {
    if (!std::isfinite(value) || value <= 0) {
        js::throw_type_error(std::string("Queue read policy ") + name + " must be a positive number.");
    }
}

/** queuedLane(job): normalizeReviewLane(job.reviewLane ?? job.request?.reviewLane). */
std::string queued_lane(const Json& job) {
    const Json* lane = js::coalesce(member(&job, "reviewLane"), member(member(&job, "request"), "reviewLane"));
    return js::equals(lane, "fast") ? "fast" : "standard";
}

bool has_queued(const Json& snapshot, const std::string& lane) {
    const Json* jobs = member(&snapshot, "jobs");
    if (jobs == nullptr || !jobs->is_array()) return false;
    for (const Json& job : *jobs) {
        if (js::equals(member(&job, "status"), "queued") && queued_lane(job) == lane) return true;
    }
    return false;
}

int count_queued(const Json& snapshot, const std::string& lane) {
    const Json* jobs = member(&snapshot, "jobs");
    if (jobs == nullptr || !jobs->is_array()) return 0;
    int count = 0;
    for (const Json& job : *jobs) {
        if (js::equals(member(&job, "status"), "queued") && queued_lane(job) == lane) ++count;
    }
    return count;
}

/** QueueReadFailure: which read failed, with the original error. */
struct QueueReadFailure {
    std::string operation;
    std::exception_ptr cause;
};

template <typename Read>
Json read_queue(const std::string& operation, Read&& read) {
    try {
        return read();
    } catch (...) {
        throw QueueReadFailure{operation, std::current_exception()};
    }
}

} // namespace

// ---- queue-read-backoff.mjs ----

void validate_queue_read_policy(const QueueReadPolicy& policy) {
    positive_number(policy.initial_delay_ms, "initialDelayMs");
    positive_number(policy.max_delay_ms, "maxDelayMs");
    positive_number(policy.multiplier, "multiplier");
    positive_number(policy.max_consecutive_failures, "maxConsecutiveFailures");
    positive_number(policy.max_failure_duration_ms, "maxFailureDurationMs");
    if (policy.multiplier < 1) js::throw_type_error("Queue read policy multiplier must be at least 1.");
    if (policy.max_delay_ms < policy.initial_delay_ms) {
        js::throw_type_error("Queue read policy maxDelayMs must not be shorter than initialDelayMs.");
    }
}

QueueReadBackoff::QueueReadBackoff(QueueReadPolicy policy) : policy_(policy) { validate_queue_read_policy(policy_); }

QueueReadFailureRecord QueueReadBackoff::record_failure(long long now_ms) {
    failures_ += 1;
    if (!first_failure_at_) first_failure_at_ = now_ms;
    QueueReadFailureRecord record;
    record.consecutive_failures = failures_;
    record.elapsed_ms = std::max(0LL, now_ms - *first_failure_at_);
    const double delay =
        std::min(policy_.max_delay_ms, policy_.initial_delay_ms * std::pow(policy_.multiplier, failures_ - 1));
    record.delay_ms = static_cast<long long>(delay);
    record.exhausted = failures_ >= policy_.max_consecutive_failures
                       || static_cast<double>(record.elapsed_ms) >= policy_.max_failure_duration_ms;
    return record;
}

std::optional<QueueReadRecovery> QueueReadBackoff::record_success(long long now_ms) {
    if (failures_ == 0) return std::nullopt;
    QueueReadRecovery recovered{failures_, std::max(0LL, now_ms - first_failure_at_.value_or(now_ms))};
    failures_ = 0;
    first_failure_at_.reset();
    return recovered;
}

QueueReadUnavailableError::QueueReadUnavailableError(std::string operation_name, int failures, long long elapsed,
                                                     std::exception_ptr error)
    : std::runtime_error("Review queue " + operation_name + " kept failing: " + std::to_string(failures)
                         + " consecutive failure(s) over " + std::to_string(elapsed) + " ms."),
      operation(std::move(operation_name)),
      consecutive_failures(failures),
      elapsed_ms(elapsed),
      cause(std::move(error)) {}

Json describe_queue_read_error(const std::exception_ptr& error) {
    Json kind = Json::object();
    try {
        std::rethrow_exception(error);
    } catch (const js::ThrownError& thrown) {
        kind["errorName"] = thrown.name();
    } catch (const std::exception&) {
        kind["errorName"] = "Error";
    } catch (...) {
        kind["errorName"] = "object";
    }
    return kind;
}

// ---- review-job-scheduler.mjs ----

DrainOutcome drain_review_jobs(const DrainOptions& options) {
    if (!options.jobs.claim_next || !options.jobs.state) {
        js::throw_type_error("Review job scheduler requires a persistent job store.");
    }
    if (!options.run) js::throw_type_error("Review job scheduler requires a runner.");
    if (options.concurrency < 1) js::throw_type_error("Review job concurrency must be a positive integer.");
    const int fast_lane_slots = cli::config::fast_lane_reservation(
        options.concurrency, options.reservation.is_null() ? nullptr : &options.reservation);
    QueueReadBackoff backoff(options.queue_read_policy);
    const auto clock = options.clock ? options.clock : system_now_ms;
    const auto sleep = options.sleep ? options.sleep : [](std::chrono::milliseconds delay) {
        std::this_thread::sleep_for(delay);
    };
    const auto log_event = options.log_event ? options.log_event
                                             : [](const std::string&, const Json&, const std::string&) {};

    struct Running {
        std::thread thread;
        bool done = false;
    };
    std::mutex mutex;
    std::condition_variable changed;
    std::vector<std::shared_ptr<Running>> active;
    int standard_running = 0;
    int fast_running = 0;
    int ran = 0;
    std::uint64_t completions = 0;
    std::exception_ptr run_failure;
    const int standard_capacity = options.concurrency - fast_lane_slots;
    const int fast_capacity = fast_lane_slots;

    const auto active_count = [&] {
        std::lock_guard<std::mutex> guard(mutex);
        return static_cast<int>(active.size());
    };
    // Joins the threads of the runs that have finished. Called by the drain thread only.
    const auto reap = [&] {
        std::vector<std::shared_ptr<Running>> finished;
        {
            std::lock_guard<std::mutex> guard(mutex);
            const auto split = std::stable_partition(active.begin(), active.end(),
                                                     [](const std::shared_ptr<Running>& run) { return !run->done; });
            finished.assign(split, active.end());
            active.erase(split, active.end());
        }
        for (const auto& run : finished) {
            if (run->thread.joinable()) run->thread.join();
        }
    };
    const auto settle_active = [&] {
        std::unique_lock<std::mutex> lock(mutex);
        changed.wait(lock, [&] {
            return std::all_of(active.begin(), active.end(), [](const auto& run) { return run->done; });
        });
        lock.unlock();
        reap();
    };

    const auto launch = [&](const std::string& lane) -> bool {
        const Json job = read_queue("claimNext", [&] { return options.jobs.claim_next(lane); });
        if (job.is_null()) return false;
        ran += 1;
        auto running = std::make_shared<Running>();
        {
            std::lock_guard<std::mutex> guard(mutex);
            if (lane == "standard") standard_running += 1;
            else fast_running += 1;
            active.push_back(running);
        }
        running->thread = std::thread([&, running, job, lane] {
            std::exception_ptr failure;
            try {
                options.run(job);
            } catch (...) {
                // One failure does not end the drain: the other running reviews finish first.
                failure = std::current_exception();
            }
            std::lock_guard<std::mutex> guard(mutex);
            if (failure && !run_failure) run_failure = failure;
            if (lane == "standard") standard_running -= 1;
            else fast_running -= 1;
            running->done = true;
            completions += 1;
            changed.notify_all();
        });
        return true;
    };

    const auto admit = [&]() -> Json {
        Json snapshot = read_queue("state", [&] { return options.jobs.state(); });
        while (active_count() < options.concurrency) {
            int fast_now = 0;
            int standard_now = 0;
            {
                std::lock_guard<std::mutex> guard(mutex);
                fast_now = fast_running;
                standard_now = standard_running;
            }
            if (has_queued(snapshot, "fast") && fast_now < fast_capacity && launch("fast")) {
                snapshot = read_queue("state", [&] { return options.jobs.state(); });
                continue;
            }
            if (standard_now < standard_capacity && has_queued(snapshot, "standard") && launch("standard")) {
                snapshot = read_queue("state", [&] { return options.jobs.state(); });
                continue;
            }
            break;
        }
        return snapshot;
    };

    try {
    for (;;) {
        reap();
        std::uint64_t seen = 0;
        {
            std::lock_guard<std::mutex> guard(mutex);
            seen = completions;
        }
        std::exception_ptr failure;
        {
            std::lock_guard<std::mutex> guard(mutex);
            failure = run_failure;
        }
        if (failure) {
            settle_active();
            std::rethrow_exception(failure);
        }
        Json snapshot;
        try {
            snapshot = admit();
        } catch (const QueueReadFailure& error) {
            const QueueReadFailureRecord record = backoff.record_failure(clock());
            // Never the body, the diff or the job: the kind, the count and the timing only.
            Json detail = Json::object();
            detail["operation"] = error.operation;
            const Json kind = options.describe_error ? options.describe_error(error.cause)
                                                     : describe_queue_read_error(error.cause);
            for (auto it = kind.begin(); it != kind.end(); ++it) detail[it.key()] = it.value();
            detail["consecutiveFailures"] = record.consecutive_failures;
            detail["elapsedMs"] = record.elapsed_ms;
            detail["activeReviews"] = active_count();
            if (record.exhausted) {
                log_event("review_queue_read_gave_up", detail, "error");
                settle_active();
                throw QueueReadUnavailableError(error.operation, record.consecutive_failures, record.elapsed_ms,
                                                error.cause);
            }
            detail["nextRetryMs"] = record.delay_ms;
            log_event("review_queue_read_failed", detail, "warn");
            sleep(std::chrono::milliseconds(record.delay_ms));
            continue;
        }
        if (const auto recovered = backoff.record_success(clock())) {
            Json detail = Json::object();
            detail["consecutiveFailures"] = recovered->consecutive_failures;
            detail["elapsedMs"] = recovered->elapsed_ms;
            log_event("review_queue_read_recovered", detail, "info");
        }

        std::unique_lock<std::mutex> lock(mutex);
        if (active.empty() || std::all_of(active.begin(), active.end(), [](const auto& run) { return run->done; })) {
            const bool idle = active.empty();
            lock.unlock();
            if (!idle) continue; // a run settled between admit and here: reap it, then look again
            DrainOutcome outcome;
            outcome.ran = ran;
            outcome.held_fast = fast_lane_slots == 0 ? count_queued(snapshot, "fast") : 0;
            return outcome;
        }
        // Promise.race([...active, sleep(250 ms)]): wake when a run settles or the interval passes.
        changed.wait_for(lock, options.queue_check_interval, [&] { return completions != seen; });
    }
    } catch (...) {
        // Never leave a running review's thread behind: wait for the runs, then pass the error on.
        settle_active();
        throw;
    }
}

// ---- auxiliary-model-selection.mjs ----

std::string select_auxiliary_reviewer(const std::vector<Json>& active_requests) {
    static const char* const kReviewers[] = {"codex-sol", "claude-opus"};
    std::map<std::string, int> running{{kReviewers[0], 0}, {kReviewers[1], 0}};
    for (const Json& request : active_requests) {
        if (!js::equals(member(&request, "stage"), "reviewer")) continue;
        const Json* options = member(&request, "options");
        const Json* reviewer = nullptr;
        Json forced;
        if (js::equals(member(options, "purpose"), "auxiliary")) {
            reviewer = member(options, "reviewer");
        } else if (const auto chosen = forced_reviewer_for(member(options, "forcedModel"))) {
            forced = *chosen;
            reviewer = &forced;
        } else {
            reviewer = member(options, "reviewer");
        }
        if (reviewer != nullptr && reviewer->is_string()) {
            const auto found = running.find(reviewer->get<std::string>());
            if (found != running.end()) found->second += 1;
        }
    }
    // Equal load prefers Luna; the choice is made when a worker becomes free.
    std::string best = kReviewers[0];
    for (const char* reviewer : kReviewers) {
        if (running[reviewer] < running[best]) best = reviewer;
    }
    return best;
}

// ---- worker-pool.mjs ----

StageWorkerExited::StageWorkerExited(const std::string& how)
    : std::runtime_error("PR review worker exited (" + how + ").") {}

struct StagePool::Task {
    std::string id;
    Json request;
    int priority = 1;
    std::string review_lane = "standard";
    std::string status = "queued";
    std::string created_at;
    Json started_at;
    Json worker_id;
    ProgressCall on_progress;
    std::atomic<bool> cancel{false};
    bool settled = false;
    bool failed = false;
    Json result;
    std::exception_ptr error;
    std::condition_variable done;
};

StagePool::StagePool(StagePoolOptions options) : options_(std::move(options)) {
    if (options_.size < 1) js::throw_type_error("PR review worker count must be a positive integer.");
    size_ = options_.size;
    reservation_ = cli::config::fast_lane_reservation(
        size_, options_.fast_lane_slots.is_null() ? nullptr : &options_.fast_lane_slots);
    if (!options_.create_id) options_.create_id = [] { return cli::new_random_uuid(); };
    if (!options_.now) options_.now = iso_now_text;
    if (!options_.on_state_change) options_.on_state_change = [](const Json&) {};
    if (!options_.log) options_.log = [](const std::string&, const Json&, const std::string&) {};
    if (!options_.launch) throw std::invalid_argument("A stage pool needs a launcher.");
    for (int index = 0; index < size_; ++index) {
        const std::string id = "worker-" + std::to_string(next_worker_id_++);
        idle_.push_back(id);
        Json detail = Json::object();
        detail["workerId"] = id;
        detail["workers"] = index + 1;
        options_.log("review_worker_spawned", detail, "info");
    }
}

StagePool::~StagePool() {
    try {
        close();
    } catch (...) {
    }
}

Json StagePool::run(const Json& request, const StageRunOptions& run_options) {
    std::unique_lock<std::mutex> lock(mutex_);
    if (closing_) throw std::runtime_error("PR review worker pool is closing.");
    if (run_options.priority < 0) js::throw_type_error("PR review task priority must be a non-negative integer.");
    auto task = std::make_shared<Task>();
    task->id = options_.create_id();
    task->request = request;
    task->priority = run_options.priority;
    task->review_lane = run_options.review_lane == "fast" ? "fast" : "standard";
    task->created_at = options_.now();
    task->on_progress = run_options.on_progress;
    // Stable priority insertion: a ready model review does not wait behind diagnostics queued
    // first, and equal-priority tasks keep their arrival order. Fast-lane tasks go first.
    const auto position = std::find_if(waiting_.begin(), waiting_.end(), [&](const std::shared_ptr<Task>& candidate) {
        if (candidate->review_lane != task->review_lane) return task->review_lane == "fast";
        return candidate->priority > task->priority;
    });
    waiting_.insert(position, task);
    notify_state(lock);
    dispatch_locked();
    notify_state(lock);
    task->done.wait(lock, [&] { return task->settled; });
    if (task->failed) std::rethrow_exception(task->error);
    return task->result;
}

Json StagePool::state() {
    std::lock_guard<std::mutex> guard(mutex_);
    return state_locked();
}

Json StagePool::state_locked() const {
    Json out = Json::object();
    Json workers = Json::object();
    workers["configured"] = size_;
    workers["fastLaneReserved"] = reservation_;
    workers["idle"] = static_cast<int>(idle_.size());
    workers["running"] = static_cast<int>(active_.size());
    out["workers"] = workers;
    Json queued = Json::array();
    for (const auto& task : waiting_) queued.push_back(task_state(*task));
    out["queued"] = queued;
    Json running = Json::array();
    for (const auto& task : active_) running.push_back(task_state(*task));
    out["running"] = running;
    return out;
}

Json StagePool::task_state(const Task& task) const {
    const Json* request = task.request.is_object() ? &task.request : nullptr;
    const Json* stage = member(request, "stage");
    const Json* repository = member(request, "repository");
    const Json* number = member(request, "number");
    const Json* local_pr_id = member(request, "localPrId");
    Json out = Json::object();
    out["id"] = task.id;
    out["stage"] = stage != nullptr && stage->is_string() ? *stage : Json("review");
    out["repository"] = repository != nullptr && repository->is_string() ? *repository : Json(nullptr);
    out["number"] = number != nullptr && number->is_number() && std::floor(number->get<double>()) == number->get<double>()
                        ? *number
                        : Json(nullptr);
    out["localPrId"] = local_pr_id != nullptr && local_pr_id->is_string() ? *local_pr_id : Json(nullptr);
    out["priority"] = task.priority;
    out["reviewLane"] = task.review_lane;
    out["status"] = task.status;
    out["createdAt"] = task.created_at;
    out["startedAt"] = task.started_at;
    out["workerId"] = task.worker_id;
    return out;
}

void StagePool::notify_state(std::unique_lock<std::mutex>& lock) {
    const Json snapshot = state_locked();
    lock.unlock();
    try {
        options_.on_state_change(snapshot);
    } catch (...) {
        // Worker observability is best-effort; a listener never interrupts review execution.
    }
    lock.lock();
}

void StagePool::reap_locked() {
    for (auto& thread : finished_) {
        if (thread.joinable()) thread.join();
    }
    finished_.clear();
}

void StagePool::dispatch_locked() {
    reap_locked();
    while (!closing_ && !idle_.empty() && !waiting_.empty()) {
        int standard_running = 0;
        for (const auto& task : active_) {
            if (task->review_lane == "standard") ++standard_running;
        }
        const int fast_running = static_cast<int>(active_.size()) - standard_running;
        const int standard_capacity = size_ - reservation_;
        const int fast_capacity = reservation_;
        const auto found = std::find_if(waiting_.begin(), waiting_.end(), [&](const std::shared_ptr<Task>& task) {
            return task->review_lane == "fast" ? fast_running < fast_capacity : standard_running < standard_capacity;
        });
        if (found == waiting_.end()) return;
        const std::string slot = idle_.front();
        idle_.pop_front();
        std::shared_ptr<Task> task = *found;
        waiting_.erase(found);
        const Json* options = member(&task->request, "options");
        if (js::equals(member(&task->request, "stage"), "reviewer") && js::equals(member(options, "purpose"), "auxiliary")) {
            std::vector<Json> requests;
            for (const auto& running : active_) requests.push_back(running->request);
            const std::string reviewer = select_auxiliary_reviewer(requests);
            Json request = js::spread_copy(task->request);
            Json merged = js::spread_copy(*options);
            merged["reviewer"] = reviewer;
            merged["forcedModel"] = "";
            merged["forcedEffort"] = "";
            request["options"] = merged;
            task->request = request;
            Json detail = Json::object();
            detail["reviewer"] = reviewer;
            const Json* id = member(&task->request, "localPrId");
            detail["localPrId"] = id != nullptr ? *id : Json(nullptr);
            detail["reason"] = "fewest_active_review_calls";
            options_.log("auxiliary_model_selected", detail, "info");
        }
        task->worker_id = slot;
        task->status = "running";
        task->started_at = options_.now();
        active_.push_back(task);
        std::thread thread([this, task, slot] { execute(task, slot); });
        threads_.emplace(thread.get_id(), std::move(thread));
    }
}

void StagePool::execute(std::shared_ptr<Task> task, std::string slot) {
    Json result;
    std::exception_ptr error;
    bool worker_exited = false;
    std::string exit_how;
    try {
        result = options_.launch(
            task->request,
            [&](const Json& progress) {
                if (!task->on_progress) return;
                try {
                    task->on_progress(progress);
                } catch (const std::exception& failure) {
                    Json detail = Json::object();
                    const Json* id = member(&task->request, "localPrId");
                    detail["localPrId"] = id != nullptr ? *id : Json();
                    detail["error"] = std::string("Error: ") + failure.what();
                    options_.log("review_progress_failed", detail, "warn");
                }
            },
            task->cancel, slot);
    } catch (const StageWorkerExited& exited) {
        error = std::current_exception();
        worker_exited = true;
        exit_how = exited.what();
    } catch (...) {
        error = std::current_exception();
    }
    std::unique_lock<std::mutex> lock(mutex_);
    const auto position = std::find(active_.begin(), active_.end(), task);
    const bool owned = position != active_.end();
    if (owned) active_.erase(position);
    if (worker_exited) {
        // Node forks a replacement worker under a new id when one dies.
        Json detail = Json::object();
        detail["workerId"] = slot;
        detail["reason"] = exit_how;
        detail["closing"] = closing_;
        options_.log("review_worker_exited", detail, closing_ ? "info" : "warn");
        if (!closing_) {
            const std::string replacement = "worker-" + std::to_string(next_worker_id_++);
            idle_.push_back(replacement);
            Json spawned = Json::object();
            spawned["workerId"] = replacement;
            spawned["workers"] = size_;
            options_.log("review_worker_spawned", spawned, "info");
        }
    } else if (!closing_) {
        idle_.push_back(slot);
    }
    if (!task->settled) {
        task->settled = true;
        if (error) {
            task->failed = true;
            task->error = error;
            task->status = "failed";
        } else {
            task->result = std::move(result);
            task->status = "completed";
        }
        task->done.notify_all();
    }
    notify_state(lock);
    dispatch_locked();
    notify_state(lock);
    // Last, with the lock held: hand this thread to the reaper (it cannot join itself). Nothing
    // after this needs the lock, so a joiner holding it never waits on this thread.
    const auto own = threads_.find(std::this_thread::get_id());
    if (own != threads_.end()) {
        finished_.push_back(std::move(own->second));
        threads_.erase(own);
    }
    drained_.notify_all();
}

void StagePool::close() {
    std::unique_lock<std::mutex> lock(mutex_);
    if (closing_ && active_.empty() && threads_.empty()) {
        reap_locked();
        return;
    }
    closing_ = true;
    const auto closed = std::make_exception_ptr(std::runtime_error("PR review worker pool closed."));
    for (const auto& task : waiting_) {
        task->settled = true;
        task->failed = true;
        task->error = closed;
        task->done.notify_all();
    }
    waiting_.clear();
    for (const auto& task : active_) {
        task->cancel = true;
        if (!task->settled) {
            task->settled = true;
            task->failed = true;
            task->error = closed;
            task->done.notify_all();
        }
    }
    drained_.wait(lock, [&] { return threads_.empty(); });
    active_.clear();
    reap_locked();
    idle_.clear();
    notify_state(lock);
}

// ---- review-stage-workers.mjs ----

const std::vector<StageQueueDefinition>& stage_queue_definitions() {
    static const std::vector<StageQueueDefinition> definitions = {
        {"anatomia", "Anatomia", {review_work_stage::analyze, review_work_stage::initial_analyze}},
        {"tests", "登録テスト", {review_work_stage::test}},
        {"review", "モデルレビュー", {review_work_stage::review}},
        {"security", "セキュリティ診断", {review_work_stage::security}},
    };
    return definitions;
}

ReviewStageWorkers::ReviewStageWorkers(ReviewStageWorkersOptions options) {
    on_state_change_ = options.on_state_change ? options.on_state_change : [](const Json&) {};
    for (const StageQueueDefinition& definition : stage_queue_definitions()) {
        StagePoolOptions pool;
        pool.size = options.size;
        pool.fast_lane_slots = options.fast_lane_slots;
        pool.launch = options.launcher_for(definition.id);
        pool.create_id = options.create_id;
        pool.now = options.now;
        pool.log = options.log;
        pool.on_state_change = [this](const Json&) { notify_state(); };
        pools_.emplace_back(definition.id, std::make_unique<StagePool>(std::move(pool)));
    }
    constructing_ = false;
}

Json ReviewStageWorkers::run(const Json& work, const StageRunOptions& run_options) {
    const Json* stage = member(&work, "stage");
    for (std::size_t index = 0; index < stage_queue_definitions().size(); ++index) {
        const StageQueueDefinition& definition = stage_queue_definitions()[index];
        const bool matches = stage != nullptr && stage->is_string()
                             && std::find(definition.stages.begin(), definition.stages.end(), stage->get<std::string>())
                                    != definition.stages.end();
        if (matches) return pools_[index].second->run(work, run_options);
    }
    throw std::runtime_error("Unsupported review work stage '" + js::to_string(stage) + "'.");
}

Json ReviewStageWorkers::state() {
    Json queues = Json::array();
    for (std::size_t index = 0; index < pools_.size(); ++index) {
        const StageQueueDefinition& definition = stage_queue_definitions()[index];
        Json entry = Json::object();
        entry["id"] = definition.id;
        entry["label"] = definition.label;
        const Json pool = pools_[index].second->state();
        for (auto it = pool.begin(); it != pool.end(); ++it) entry[it.key()] = it.value();
        queues.push_back(entry);
    }
    Json out = Json::object();
    out["queues"] = queues;
    return out;
}

void ReviewStageWorkers::close() {
    for (auto& [id, pool] : pools_) pool->close();
}

void ReviewStageWorkers::notify_state() {
    if (constructing_) return;
    try {
        on_state_change_(state());
    } catch (...) {
        // UI invalidation must not change review scheduling or worker lifetime.
    }
}

} // namespace revisor::worker
