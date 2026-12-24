// Domain: persistent-review-state
#include "store/job_store.hpp"

#include "cli/file_lock.hpp"
#include "common/js_json.hpp"
#include "common/js_ops.hpp"
#include "common/js_string.hpp"
#include "common/js_value.hpp"
#include "common/node_path.hpp"

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <set>

#ifdef _WIN32
#include <process.h>
#include <windows.h>
#else
#include <signal.h>
#include <unistd.h>
#endif

namespace revisor::store {

namespace {

constexpr std::string_view kLegacyJobsFile = "revisor.jobs.json";
constexpr std::size_t kCompactionBatch = 10;

[[noreturn]] void revisor_error(const std::string& message) { throw js::ThrownError("RevisorError", message); }

struct ColumnSpec {
    const char* name;
    const char* type;
};
constexpr ColumnSpec kColumns[] = {
    {"status", "TEXT"},        {"review_lane", "TEXT"}, {"job_key", "TEXT"},     {"local_pr_id", "TEXT"},
    {"repository", "TEXT"},    {"number", "INTEGER"},   {"attempts", "INTEGER"}, {"claimed_pid", "INTEGER"},
    {"error", "TEXT"},         {"created_at", "TEXT"},  {"updated_at", "TEXT"},  {"fast_lane_sequence", "INTEGER"},
};
constexpr const char* kIndexes[] = {
    "CREATE INDEX IF NOT EXISTS jobs_queue_order ON jobs (status, review_lane, fast_lane_sequence, created_at)",
    "CREATE INDEX IF NOT EXISTS jobs_job_key ON jobs (job_key)",
    "CREATE INDEX IF NOT EXISTS jobs_local_pr_id ON jobs (local_pr_id)",
    "CREATE INDEX IF NOT EXISTS jobs_created_at ON jobs (created_at)",
};
constexpr const char* kIndexNames[] = {"jobs_queue_order", "jobs_job_key", "jobs_local_pr_id", "jobs_created_at"};

constexpr const char* kPreviousReviewSchema = R"(
  CREATE TABLE IF NOT EXISTS job_previous_reviews (
    job_id TEXT PRIMARY KEY,
    local_pr_id TEXT,
    attempt_id TEXT,
    created_at TEXT,
    record TEXT NOT NULL
  )
)";

constexpr const char* kRetainedRequestFields[] = {
    "localPrId", "repository", "number",       "headSha",      "headRef",          "headRepository",
    "baseRef",   "baseSha",    "reviewLane",   "reviewMode",   "verificationTargets", "reusedStages",
    "riskReassessment", "reviewedContentUnchanged", "previousReviewRef",
};

constexpr const char* kClaimOrder = "CASE WHEN review_lane = 'fast' THEN 0 ELSE 1 END,"
                                    " CASE WHEN review_lane = 'fast' THEN fast_lane_sequence END, created_at, id";

bool is_safe_integer(const Json* value) {
    if (!js::is_number(value)) return false;
    const double n = js::to_number(value);
    return std::isfinite(n) && std::floor(n) == n && std::fabs(n) <= 9007199254740991.0;
}

Value integer_or_null(const Json* value) {
    if (!is_safe_integer(value)) return std::monostate{};
    return js::to_number(value);
}

const Json* coalesce_chain(std::initializer_list<const Json*> values) {
    for (const Json* value : values)
        if (!js::nullish(value)) return value;
    return nullptr;
}

/** `left.localeCompare(right)` with V8's TypeError for a missing receiver. */
int compare_text(const Json* left, const Json* right) {
    if (js::nullish(left)) {
        js::throw_type_error("Cannot read properties of " + std::string(left == nullptr ? "undefined" : "null")
                             + " (reading 'localeCompare')");
    }
    if (!left->is_string()) js::throw_type_error("localeCompare is not a function");
    return js::locale_compare(left->get_ref<const std::string&>(), js::to_string(right));
}

void assign(Json& object, const char* key, const Json* value) {
    if (value == nullptr) js::erase_key(object, key);
    else object[key] = *value;
}

Value bind_required(const Json* value, std::size_t parameter) {
    if (value == nullptr) {
        throw js::ThrownError("TypeError",
                              "Provided value cannot be bound to SQLite parameter " + std::to_string(parameter) + ".");
    }
    return bind_json(value, parameter);
}

bool is_settled_status(const Json* status) { return js::equals(status, "completed") || js::equals(status, "failed"); }

bool is_inline_previous_review(const Json* value) {
    return value != nullptr && (value->is_object() || value->is_array());
}

long long own_pid() {
#ifdef _WIN32
    return _getpid();
#else
    return static_cast<long long>(::getpid());
#endif
}

bool default_process_is_gone(const Json* pid_value) {
    if (!js::is_number(pid_value)) return true;
    const double raw = js::to_number(pid_value);
    if (!std::isfinite(raw) || std::floor(raw) != raw) return true;
    const auto pid = static_cast<long long>(raw);
    if (pid == own_pid()) return false;
#ifdef _WIN32
    if (pid <= 0) return false;
    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, static_cast<DWORD>(pid));
    if (process == nullptr) return GetLastError() == ERROR_INVALID_PARAMETER;
    DWORD code = 0;
    const bool running = GetExitCodeProcess(process, &code) && code == STILL_ACTIVE;
    CloseHandle(process);
    return !running;
#else
    if (pid > 0x7fffffff || pid < -0x7fffffff) return true;
    if (::kill(static_cast<pid_t>(pid), 0) == 0) return false;
    return errno == ESRCH;
#endif
}

std::string column_list() {
    std::string out;
    for (const ColumnSpec& column : kColumns) {
        if (!out.empty()) out += ", ";
        out += column.name;
    }
    return out;
}

const std::string& save_job_row_sql() {
    static const std::string sql = [] {
        std::string marks;
        std::string updates;
        for (const ColumnSpec& column : kColumns) {
            marks += ", ?";
            if (!updates.empty()) updates += ", ";
            updates += std::string(column.name) + " = excluded." + column.name;
        }
        return "INSERT INTO jobs (id, record, " + column_list() + ") VALUES (?, ?" + marks
               + ") ON CONFLICT(id) DO UPDATE SET record = excluded.record, " + updates;
    }();
    return sql;
}

std::set<std::string> present_columns(Executor& db) {
    std::set<std::string> names;
    for (const Row& row : db.query("PRAGMA table_info(jobs)")) names.insert(row.text("name"));
    return names;
}

bool columns_missing(Executor& db) {
    const auto names = present_columns(db);
    for (const ColumnSpec& column : kColumns)
        if (!names.count(column.name)) return true;
    return false;
}

bool indexes_missing(Executor& db) {
    std::set<std::string> names;
    for (const Row& row : db.query("SELECT name FROM sqlite_master WHERE type = 'index' AND tbl_name = 'jobs'")) {
        names.insert(row.text("name"));
    }
    for (const char* name : kIndexNames)
        if (!names.count(name)) return true;
    return false;
}

std::string job_key(const Json& request) {
    const Json* repository = js::get_strict(&request, "repository", "request.repository");
    return js::to_string(repository) + "#" + js::to_string(js::get(&request, "number")) + "@"
           + js::to_string(js::get(&request, "headSha"));
}

Json canonicalize_legacy_jobs(Json value) {
    const Json* version = js::get(&value, "version");
    if (!js::truthy(&value) || !js::is_number(version) || js::to_number(version) != 1
        || !js::is_array(js::get(&value, "jobs"))) {
        throw js::ThrownError("Error", "invalid schema");
    }
    Json& jobs = value["jobs"];
    for (Json& job : jobs) {
        if (!job.is_object()) js::throw_type_error("Cannot create property 'reviewLane' on a non-object job");
        const Json* request = js::get(&job, "request");
        const std::string lane = normalize_review_lane(coalesce_chain({js::get(&job, "reviewLane"), js::get(request, "reviewLane")}));
        // Copy before writing: a new key moves the members of an ordered_json object.
        Json merged = request != nullptr ? js::spread_copy(*request) : Json::object();
        job["reviewLane"] = lane;
        merged["reviewLane"] = lane;
        job["request"] = std::move(merged);
        if (lane == "fast" && !js::truthy(js::get(&job, "fastLaneEnteredAt"))) {
            assign(job, "fastLaneEnteredAt", js::get(&job, "createdAt"));
        }
    }
    auto stored = [](const Json& job) -> double {
        const Json* sequence = js::get(&job, "fastLaneSequence");
        return is_safe_integer(sequence) && js::to_number(sequence) > 0 ? js::to_number(sequence) : 0;
    };
    double last = 0;
    for (const Json& job : jobs) last = std::max(last, stored(job));
    std::vector<std::size_t> missing;
    for (std::size_t i = 0; i < jobs.size(); ++i) {
        if (js::equals(js::get(&jobs[i], "reviewLane"), "fast") && stored(jobs[i]) == 0) missing.push_back(i);
    }
    std::stable_sort(missing.begin(), missing.end(), [&](std::size_t a, std::size_t b) {
        const Json* left = coalesce_chain({js::get(&jobs[a], "fastLaneEnteredAt"), js::get(&jobs[a], "createdAt")});
        const Json* right = coalesce_chain({js::get(&jobs[b], "fastLaneEnteredAt"), js::get(&jobs[b], "createdAt")});
        return compare_text(left, right) < 0;
    });
    for (std::size_t index : missing) {
        last += 1;
        jobs[index]["fastLaneSequence"] = js::number(last);
    }
    const Json* next = js::get(&value, "nextFastLaneSequence");
    if (!(is_safe_integer(next) && js::to_number(next) > last)) value["nextFastLaneSequence"] = js::number(last + 1);
    return value;
}

} // namespace

std::string normalize_review_lane(const Json* value) { return js::equals(value, "fast") ? "fast" : "standard"; }

// --- job-columns.mjs -----------------------------------------------------------------------------

const std::string& job_summary_columns() {
    static const std::string columns = "id, " + column_list();
    return columns;
}

void ensure_job_columns(Db& db) {
    if (!columns_missing(db) && !indexes_missing(db)) return;
    db.transaction([](Tx& tx) {
        const auto names = present_columns(tx);
        for (const ColumnSpec& column : kColumns) {
            if (!names.count(column.name)) {
                tx.exec(std::string("ALTER TABLE jobs ADD COLUMN ") + column.name + " " + column.type);
            }
        }
        for (const char* statement : kIndexes) tx.exec(statement);
    });
}

Params job_column_values(const Json& job) {
    const Json* request = js::get(&job, "request");
    Params values;
    values.push_back(bind_json(js::get(&job, "status"), 3));
    values.push_back(normalize_review_lane(coalesce_chain({js::get(&job, "reviewLane"), js::get(request, "reviewLane")})));
    values.push_back(bind_json(js::get(&job, "key"), 5));
    values.push_back(bind_json(coalesce_chain({js::get(&job, "localPrId"), js::get(request, "localPrId")}), 6));
    values.push_back(bind_json(js::get(request, "repository"), 7));
    values.push_back(integer_or_null(js::get(request, "number")));
    const Value attempts = integer_or_null(js::get(&job, "attempts"));
    values.push_back(std::holds_alternative<std::monostate>(attempts) ? Value(0.0) : attempts);
    values.push_back(integer_or_null(js::get(&job, "claimedPid")));
    values.push_back(bind_json(js::get(&job, "error"), 11));
    values.push_back(bind_json(js::get(&job, "createdAt"), 12));
    values.push_back(bind_json(js::get(&job, "updatedAt"), 13));
    const Value sequence = integer_or_null(js::get(&job, "fastLaneSequence"));
    const bool positive = std::holds_alternative<double>(sequence) && std::get<double>(sequence) > 0;
    values.push_back(positive ? sequence : Value(std::monostate{}));
    return values;
}

void save_job_row(Executor& tx, const Json& job, const Json& record) {
    const Value id = bind_required(js::get(&job, "id"), 1);
    Params values = job_column_values(job);
    Params params;
    params.reserve(values.size() + 2);
    params.push_back(id);
    params.push_back(lapilli::json::stringify(record));
    for (Value& value : values) params.push_back(std::move(value));
    tx.exec(save_job_row_sql(), params);
}

Json job_summary_from_row(const Row& row) {
    auto col = [&](const char* name) { return value_to_json(row.at(name)); };
    Json summary = Json::object();
    summary["id"] = col("id");
    summary["key"] = col("job_key");
    summary["localPrId"] = col("local_pr_id");
    summary["status"] = col("status");
    summary["reviewLane"] = col("review_lane");
    summary["attempts"] = col("attempts");
    summary["claimedPid"] = col("claimed_pid");
    summary["error"] = col("error");
    summary["createdAt"] = col("created_at");
    summary["updatedAt"] = col("updated_at");
    summary["fastLaneSequence"] = col("fast_lane_sequence");
    Json request = Json::object();
    request["localPrId"] = col("local_pr_id");
    request["repository"] = col("repository");
    request["number"] = col("number");
    request["reviewLane"] = col("review_lane");
    summary["request"] = std::move(request);
    return summary;
}

bool has_unindexed_jobs(Executor& db) {
    return query_one(db, "SELECT 1 AS present FROM jobs WHERE status IS NULL LIMIT 1") != nullptr;
}

std::int64_t backfill_job_columns(Executor& tx) {
    const auto rows = tx.query("SELECT id FROM jobs WHERE status IS NULL");
    for (const Row& found : rows) {
        const Value& id = found.at("id");
        auto row = query_one(tx, "SELECT record FROM jobs WHERE id = ?", {id});
        if (!row) continue;
        const Json job = js::parse_json(row->text("record"));
        Json with_id = js::spread_copy(job);
        with_id["id"] = value_to_json(id);
        save_job_row(tx, with_id, job);
    }
    return static_cast<std::int64_t>(rows.size());
}

// --- job-previous-review.mjs ---------------------------------------------------------------------

void ensure_previous_review_table(Executor& db) {
    if (!query_one(db, "SELECT 1 AS present FROM sqlite_master WHERE type = 'table' AND name = 'job_previous_reviews'")) {
        db.exec(kPreviousReviewSchema);
    }
}

DetachedRequest detach_previous_review(const Json* request) {
    Json rest = js::nullish(request) ? Json::object() : js::spread_copy(*request);
    const Json* found = js::get(&rest, "previousReview");
    const Json previous = found == nullptr ? Json(nullptr) : *found;
    js::erase_key(rest, "previousReview");
    if (!is_inline_previous_review(&previous)) {
        rest["previousReviewRef"] = nullptr;
        return {std::move(rest), nullptr};
    }
    Json ref = Json::object();
    const Json* local = coalesce_chain({js::get(&rest, "localPrId"), js::get(&previous, "id")});
    ref["localPrId"] = local == nullptr ? Json(nullptr) : *local;
    const Json* attempt = js::get(&previous, "jobId");
    ref["attemptId"] = js::nullish(attempt) ? Json(nullptr) : *attempt;
    rest["previousReviewRef"] = std::move(ref);
    return {std::move(rest), previous};
}

void store_previous_review(Executor& tx, const Json& job_id, const Json& request, const Json& previous_review,
                           const Json& created_at) {
    const Json* ref = js::get(&request, "previousReviewRef");
    tx.exec("INSERT INTO job_previous_reviews (job_id, local_pr_id, attempt_id, created_at, record)"
            " VALUES (?, ?, ?, ?, ?)"
            " ON CONFLICT(job_id) DO UPDATE SET local_pr_id = excluded.local_pr_id,"
            " attempt_id = excluded.attempt_id, created_at = excluded.created_at, record = excluded.record",
            {bind_required(&job_id, 1), bind_json(js::get(ref, "localPrId"), 2), bind_json(js::get(ref, "attemptId"), 3),
             bind_json(&created_at, 4), lapilli::json::stringify(previous_review)});
}

Json attach_previous_review(Executor& db, const Json& job) {
    const Json* request = js::get(&job, "request");
    if (!js::truthy(request)) return job;
    if (is_inline_previous_review(js::get(request, "previousReview"))) return job;
    std::unique_ptr<Row> row;
    if (js::truthy(js::get(request, "previousReviewRef"))) {
        row = query_one(db, "SELECT record FROM job_previous_reviews WHERE job_id = ?",
                        {bind_required(js::get(&job, "id"), 1)});
    }
    Json out = js::spread_copy(job);
    Json merged = js::spread_copy(*request);
    merged["previousReview"] = row ? js::parse_json(row->text("record")) : Json(nullptr);
    out["request"] = std::move(merged);
    return out;
}

void drop_previous_review(Executor& tx, const Json& job_id) {
    tx.exec("DELETE FROM job_previous_reviews WHERE job_id = ?", {bind_required(&job_id, 1)});
}

std::int64_t drop_orphan_previous_reviews(Executor& tx) {
    return tx.exec("DELETE FROM job_previous_reviews WHERE job_id NOT IN (SELECT id FROM jobs)").changes;
}

// --- job-request-summary.mjs ---------------------------------------------------------------------

bool is_summarized_request(const Json* request) {
    const Json* marker = js::get(request, "summarized");
    return marker != nullptr && marker->is_boolean() && marker->get<bool>();
}

Json summarize_settled_request(const Json& request) {
    if (!js::truthy(&request) || !(request.is_object() || request.is_array())) return request;
    Json summary = Json::object();
    for (const char* field : kRetainedRequestFields) {
        if (js::has_own(request, field)) summary[field] = request.at(field);
    }
    summary["summarized"] = true;
    return summary;
}

// --- job-compaction.mjs --------------------------------------------------------------------------

bool needs_job_compaction(Executor& db) {
    auto value = get_meta(db, kJobsCompactedKey);
    return !value || value->empty();
}

namespace {

bool compact_row(Tx& tx, const Value& id) {
    auto row = query_one(tx, "SELECT record FROM jobs WHERE id = ?", {id});
    if (!row) return false;
    const Json job = js::parse_json(row->text("record"));
    const Json id_json = value_to_json(id);
    const Json* request = js::get(&job, "request");
    if (is_settled_status(js::get(&job, "status"))) {
        drop_previous_review(tx, id_json);
        if (is_summarized_request(request)) return false;
        Json compacted = js::spread_copy(job);
        compacted["id"] = id_json;
        compacted["request"] = summarize_settled_request(detach_previous_review(request).request);
        save_job_row(tx, compacted);
        return true;
    }
    DetachedRequest detached = detach_previous_review(request);
    if (detached.previous_review.is_null()) return false;
    const Json* created = js::get(&job, "createdAt");
    store_previous_review(tx, id_json, detached.request, detached.previous_review,
                          js::nullish(created) ? Json(nullptr) : *created);
    Json rewritten = js::spread_copy(job);
    rewritten["id"] = id_json;
    rewritten["request"] = detached.request;
    save_job_row(tx, rewritten);
    return true;
}

} // namespace

std::int64_t compact_jobs(Db& db) {
    std::int64_t rewritten = 0;
    db.transaction([](Tx& tx) { return backfill_job_columns(tx); });
    std::vector<Value> ids;
    for (const Row& row : db.query("SELECT id FROM jobs ORDER BY id")) ids.push_back(row.at("id"));
    for (std::size_t start = 0; start < ids.size(); start += kCompactionBatch) {
        const std::size_t end = std::min(ids.size(), start + kCompactionBatch);
        rewritten += db.transaction([&](Tx& tx) {
            std::int64_t count = 0;
            for (std::size_t i = start; i < end; ++i)
                if (compact_row(tx, ids[i])) ++count;
            return count;
        });
    }
    db.transaction([](Tx& tx) {
        drop_orphan_previous_reviews(tx);
        set_meta(tx, kJobsCompactedKey, "1");
    });
    return rewritten;
}

// --- job-store.mjs -------------------------------------------------------------------------------

std::string resolve_jobs_path(const cli::Env& env) { return resolve_state_anchor_path(env); }

JobStore::JobStore(const cli::Env& env, JobStoreOptions options)
    : path_(options.path ? *options.path : resolve_jobs_path(env)),
      target_(options.database ? *options.database : resolve_db_target(env)),
      legacy_path_(options.legacy_path
                       ? *options.legacy_path
                       : node_path::join({node_path::dirname(resolve_state_path(env)), std::string(kLegacyJobsFile)})),
      now_(options.now ? std::move(options.now) : NowFn([] { return wallclock_iso(); })),
      create_id_(options.create_id ? std::move(options.create_id) : IdFn([] { return cli::new_random_uuid(); })),
      pid_(options.pid ? std::move(options.pid) : std::function<long long()>(own_pid)),
      process_is_gone_(options.process_is_gone ? std::move(options.process_is_gone)
                                               : std::function<bool(const Json*)>(default_process_is_gone)) {}

JobStore::~JobStore() {
    try {
        close();
    } catch (...) {
    }
}

void JobStore::ready() { database(); }

void JobStore::close() {
    if (db_) {
        auto db = std::move(db_);
        db->close();
    }
}

Db& JobStore::database() {
    if (db_) {
        repair_unindexed(*db_);
        return *db_;
    }
    db_ = open();
    return *db_;
}

std::unique_ptr<Db> JobStore::open() {
    std::unique_ptr<Db> db;
    try {
        auto displaced = displace_legacy_json(path_);
        db = open_revisor_db(path_, target_);
        ensure_job_columns(*db);
        ensure_previous_review_table(*db);
        import_legacy(*db, std::move(displaced));
        if (needs_job_compaction(*db)) compact_jobs(*db);
        repair_unindexed(*db);
        return db;
    } catch (const std::exception& error) {
        if (db) {
            try {
                db->close();
            } catch (...) {
            }
        }
        if (is_boundary_error(error)) throw;
        revisor_error("Revisor job queue is unreadable: " + path_);
    }
}

void JobStore::repair_unindexed(Db& db) {
    if (!has_unindexed_jobs(db)) return;
    db.transaction([](Tx& tx) { return backfill_job_columns(tx); });
}

void JobStore::import_legacy(Db& db, std::optional<Json> displaced) {
    bool rename_aside = false;
    const bool imported = db.transaction([&](Tx& tx) {
        auto done = get_meta(tx, kJobsImportedKey);
        if (done && !done->empty()) return false;
        std::optional<Json> legacy = std::move(displaced);
        if ((!legacy || !js::truthy(&*legacy)) && legacy_path_ != path_ && cli::exists(legacy_path_)) {
            legacy = js::parse_json(cli::read_text_file(legacy_path_));
            rename_aside = true;
        }
        if (legacy && js::truthy(&*legacy)) {
            const Json value = canonicalize_legacy_jobs(*legacy);
            for (const Json& job : value.at("jobs")) save_job_row(tx, job);
            set_meta(tx, kNextFastLaneKey, js::to_string(js::get(&value, "nextFastLaneSequence")));
        }
        set_meta(tx, kJobsImportedKey, "1");
        return true;
    });
    if (imported && rename_aside) {
        try {
            archive_legacy_json(legacy_path_);
        } catch (...) {
        }
    }
}

std::vector<Json> JobStore::jobs_where(Executor& db, const std::string& condition, const Params& params) {
    std::vector<Json> jobs;
    for (const Row& row : db.query("SELECT record FROM jobs WHERE " + condition, params)) {
        jobs.push_back(js::parse_json(row.text("record")));
    }
    return jobs;
}

std::optional<Json> JobStore::load_job(Executor& db, const Json& id) {
    auto row = query_one(db, "SELECT record FROM jobs WHERE id = ?", {bind_required(&id, 1)});
    if (!row) return std::nullopt;
    return js::parse_json(row->text("record"));
}

void JobStore::save_settled(Executor& tx, Json& job) {
    const Json* request = js::get(&job, "request");
    if (request != nullptr) job["request"] = summarize_settled_request(*request);
    const Json* id = js::get(&job, "id");
    drop_previous_review(tx, id == nullptr ? Json(nullptr) : *id);
    save_job_row(tx, job);
}

EnqueueOutcome JobStore::enqueue(const Json& request, bool force) {
    const std::string key = job_key(request);
    return mutate([&](Tx& tx) {
        std::vector<Json> matching = jobs_where(tx, "job_key = ? ORDER BY id", {key});
        std::stable_sort(matching.begin(), matching.end(), [](const Json& left, const Json& right) {
            return compare_text(js::get(&right, "createdAt"), js::get(&left, "createdAt")) < 0;
        });
        for (const Json& job : matching) {
            const Json* status = js::get(&job, "status");
            if (js::equals(status, "queued") || js::equals(status, "running")) {
                return EnqueueOutcome{attach_previous_review(tx, job), false};
            }
        }
        if (!matching.empty() && js::truthy(&matching.front()) && !force) return EnqueueOutcome{matching.front(), false};
        const std::string timestamp = now_();
        const std::string lane = normalize_review_lane(js::get(&request, "reviewLane"));
        Json lane_request = js::spread_copy(request);
        lane_request["reviewLane"] = lane;
        DetachedRequest detached = detach_previous_review(&lane_request);
        const bool fast = lane == "fast";
        Json job = Json::object();
        job["id"] = create_id_();
        job["key"] = key;
        assign(job, "localPrId", js::get(&request, "localPrId"));
        job["reviewLane"] = lane;
        job["request"] = detached.request;
        job["status"] = "queued";
        job["attempts"] = 0;
        job["claimedPid"] = nullptr;
        job["error"] = nullptr;
        job["createdAt"] = timestamp;
        job["updatedAt"] = timestamp;
        job["fastLaneEnteredAt"] = fast ? Json(timestamp) : Json(nullptr);
        job["fastLaneSequence"] = fast ? js::number(take_counter(tx, kNextFastLaneKey)) : Json(nullptr);
        save_job_row(tx, job);
        if (!detached.previous_review.is_null()) {
            store_previous_review(tx, job.at("id"), detached.request, detached.previous_review, Json(timestamp));
        }
        Json out = job;
        Json out_request = js::spread_copy(job.at("request"));
        out_request["previousReview"] = detached.previous_review;
        out["request"] = std::move(out_request);
        return EnqueueOutcome{std::move(out), true};
    });
}

Json JobStore::claim_next(const Json* review_lane) {
    const bool any = js::nullish(review_lane);
    const std::string lane = any ? std::string() : normalize_review_lane(review_lane);
    return mutate([&](Tx& tx) -> Json {
        Params params;
        if (!any) params.push_back(lane);
        auto candidate = query_one(tx,
                                   std::string("SELECT id FROM jobs WHERE status = 'queued'") + (any ? "" : " AND review_lane = ?")
                                       + " ORDER BY " + kClaimOrder + " LIMIT 1",
                                   params);
        if (!candidate) return nullptr;
        auto loaded = load_job(tx, value_to_json(candidate->at("id")));
        if (!loaded) js::throw_type_error("Cannot set properties of null (setting 'status')");
        Json job = std::move(*loaded);
        job["status"] = "running";
        const Json* attempts = js::get(&job, "attempts");
        if (js::is_number(attempts)) job["attempts"] = js::number(js::to_number(attempts) + 1);
        else if (js::is_string(attempts)) job["attempts"] = attempts->get<std::string>() + "1";
        else job["attempts"] = nullptr;
        job["claimedPid"] = pid_();
        job["updatedAt"] = now_();
        save_job_row(tx, job);
        return attach_previous_review(tx, job);
    });
}

Json JobStore::promote(const Json& local_pr_id) {
    return mutate([&](Tx& tx) {
        std::vector<Json> found = jobs_where(tx, "status = 'queued' AND local_pr_id = ? ORDER BY created_at LIMIT 1",
                                             {bind_json(&local_pr_id, 1)});
        if (found.empty()) {
            revisor_error("Queued review job for local PR '" + js::to_string(&local_pr_id) + "' was not found.");
        }
        Json job = std::move(found.front());
        if (js::equals(js::get(&job, "reviewLane"), "fast")) return job;
        job["reviewLane"] = "fast";
        const Json* request = js::get(&job, "request");
        Json merged = request != nullptr ? js::spread_copy(*request) : Json::object();
        merged["reviewLane"] = "fast";
        job["request"] = std::move(merged);
        const std::string timestamp = now_();
        job["fastLaneEnteredAt"] = timestamp;
        job["fastLaneSequence"] = js::number(take_counter(tx, kNextFastLaneKey));
        job["updatedAt"] = timestamp;
        save_job_row(tx, job);
        return job;
    });
}

Json JobStore::settle(const Json& id, const Json& status, const Json& error) {
    return mutate([&](Tx& tx) {
        auto loaded = load_job(tx, id);
        if (!loaded) revisor_error("Review job '" + js::to_string(&id) + "' was not found.");
        Json job = std::move(*loaded);
        if (is_settled_status(js::get(&job, "status"))) return job;
        job["status"] = status;
        job["error"] = error;
        job["claimedPid"] = nullptr;
        job["updatedAt"] = now_();
        if (is_settled_status(&status)) save_settled(tx, job);
        else save_job_row(tx, job);
        return job;
    });
}

ReclaimOutcome JobStore::reclaim_abandoned() {
    return mutate([&](Tx& tx) {
        ReclaimOutcome outcome;
        for (Json& job : jobs_where(tx, "status = 'running'")) {
            if (!js::equals(js::get(&job, "status"), "running") || !process_is_gone_(js::get(&job, "claimedPid"))) continue;
            job["claimedPid"] = nullptr;
            job["updatedAt"] = now_();
            const Json* attempts = js::get(&job, "attempts");
            if (js::to_number(attempts) >= kMaxJobAttempts) {
                job["status"] = "failed";
                job["error"] = "The review worker died " + js::to_string(attempts)
                               + " time(s); Revisor stopped retrying it. See the local "
                               + node_path::basename(path_ + ".worker.log") + " for the worker output.";
                save_settled(tx, job);
                outcome.exhausted.push_back(job);
                continue;
            }
            job["status"] = "queued";
            save_job_row(tx, job);
            outcome.requeued.push_back(job);
        }
        return outcome;
    });
}

Json JobStore::abandon_for_local_pr(const Json* local_pr_id, const Json* reason) {
    if (!js::is_string(local_pr_id) || js::trim(local_pr_id->get_ref<const std::string&>()).empty()) {
        revisor_error("Abandoning review jobs requires a local PR id.");
    }
    if (!js::is_string(reason) || js::trim(reason->get_ref<const std::string&>()).empty()) {
        revisor_error("Abandoning review jobs requires a reason.");
    }
    return mutate([&](Tx& tx) {
        Json abandoned = Json::array();
        for (Json& job : jobs_where(tx, "status IN ('queued', 'running') AND local_pr_id = ? ORDER BY id",
                                    {*local_pr_id->get_ptr<const std::string*>()})) {
            job["status"] = "failed";
            job["error"] = *reason;
            job["claimedPid"] = nullptr;
            job["updatedAt"] = now_();
            save_settled(tx, job);
            abandoned.push_back(std::move(job));
        }
        return abandoned;
    });
}

Json JobStore::get(const Json& id) {
    Db& db = database();
    auto job = load_job(db, id);
    return job ? attach_previous_review(db, *job) : Json(nullptr);
}

Json JobStore::list() {
    Json out = Json::array();
    for (Json& job : jobs_where(database(), "1 = 1 ORDER BY created_at DESC")) out.push_back(std::move(job));
    return out;
}

Json JobStore::state() {
    std::vector<Json> jobs;
    for (const Row& row : database().query("SELECT " + job_summary_columns() + " FROM jobs")) {
        jobs.push_back(job_summary_from_row(row));
    }
    std::stable_sort(jobs.begin(), jobs.end(), [](const Json& left, const Json& right) {
        return compare_text(js::get(&right, "createdAt"), js::get(&left, "createdAt")) < 0;
    });
    std::int64_t queued = 0;
    std::int64_t running = 0;
    std::int64_t standard = 0;
    std::int64_t fast = 0;
    Json list = Json::array();
    for (Json& job : jobs) {
        const Json* status = js::get(&job, "status");
        const bool is_queued = js::equals(status, "queued");
        const bool is_running = js::equals(status, "running");
        if (is_queued) ++queued;
        if (is_running) ++running;
        if (is_queued || is_running) {
            if (js::equals(js::get(&job, "reviewLane"), "standard")) ++standard;
            if (js::equals(js::get(&job, "reviewLane"), "fast")) ++fast;
        }
        list.push_back(std::move(job));
    }
    Json out = Json::object();
    out["queued"] = queued;
    out["running"] = running;
    out["lanes"] = Json::object();
    out["lanes"]["standard"] = standard;
    out["lanes"]["fast"] = fast;
    out["jobs"] = std::move(list);
    return out;
}

} // namespace revisor::store
