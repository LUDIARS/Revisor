// Domain: persistent-review-state
#include "store/retention.hpp"

#include "cli/github_access.hpp"
#include "common/js_json.hpp"
#include "common/js_ops.hpp"
#include "common/js_string.hpp"
#include "common/js_value.hpp"
#include "common/numbers.hpp"
#include "store/handoff_store.hpp"
#include "store/job_store.hpp"

#include "lapilli/fs.hpp"

#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <set>

#ifdef _WIN32
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace revisor::store {

namespace {

constexpr double kDayMs = 24.0 * 60 * 60 * 1000;
constexpr const char* kRetentionKey = "retention";
constexpr const char* kSettledJobs = "status IN ('completed', 'failed') AND COALESCE(updated_at, created_at) < ?";
constexpr std::int64_t kJobBatch = 200;
constexpr const char* kHandoffContent = "session_id <> '' AND updated_at < ?";
constexpr const char* kHandoffMarkers = "session_id = '' AND updated_at < ?";
constexpr const char* kHeaderPrefix = "# revisor worker log since ";

std::string iso(double ms) { return cli::iso_time(static_cast<long long>(std::floor(ms))); }

std::optional<std::string> iso_or_null(const Json* value) {
    if (js::is_string(value) && !value->get_ref<const std::string&>().empty()) return value->get<std::string>();
    return std::nullopt;
}

Json with_retention_mark(const Json& record, const char* key, const std::string& at) {
    Json out = js::spread_copy(record);
    const Json* existing = js::get(&record, kRetentionKey);
    Json mark = js::nullish(existing) ? Json::object() : js::spread_copy(*existing);
    mark[key] = at;
    out[kRetentionKey] = std::move(mark);
    return out;
}

Json identifier_empty(const char* field) {
    const std::string name = field;
    if (name == "assignees" || name == "reviewers" || name == "sourceLinks") return Json::array();
    if (name == "body") return "";
    return nullptr;
}

constexpr const char* kIdentifierFields[] = {"author",    "sessionId", "noticeSessionId", "fastLaneRequestedBySessionId",
                                             "assignees", "reviewers", "body",            "sourceLinks"};

std::int64_t count_where(Executor& db, const char* table, const char* condition, const Json& cutoff) {
    return query_one(db, std::string("SELECT count(*) AS count FROM ") + table + " WHERE " + condition,
                     {bind_json(&cutoff, 1)})
        ->integer("count");
}

Json empty_counts() {
    Json counts = Json::object();
    counts["pullRequestsDeleted"] = 0;
    counts["identifiersRemoved"] = 0;
    counts["blobsRemoved"] = 0;
    counts["orphanBlobsDeleted"] = 0;
    return counts;
}

void count_plan(Json& counts, const std::string& plan) {
    auto bump = [&](const char* key) { counts[key] = counts[key].get<std::int64_t>() + 1; };
    if (plan == "delete") bump("pullRequestsDeleted");
    if (plan == "scrub" || plan == "scrub_and_drop_blobs") bump("identifiersRemoved");
    if (plan == "drop_blobs" || plan == "scrub_and_drop_blobs") bump("blobsRemoved");
}

std::string apply_plan(Tx& tx, const std::string& id, const Json& cutoffs, const std::string& at) {
    auto row = query_one(tx, "SELECT record FROM pull_requests WHERE id = ?", {id});
    if (!row) return "";
    if (query_one(tx, "SELECT 1 AS active FROM jobs WHERE local_pr_id = ? AND status IN ('queued', 'running') LIMIT 1",
                  {id})) {
        return "";
    }
    const Json record = js::parse_json(row->text("record"));
    const std::string plan = plan_pull_request(record, cutoffs, has_blobs(tx, id));
    if (plan == "delete") {
        delete_all_blobs(tx, id);
        tx.exec("DELETE FROM job_previous_reviews WHERE local_pr_id = ?", {id});
        tx.exec("DELETE FROM pull_requests WHERE id = ?", {id});
        return plan;
    }
    if (plan.empty()) return "";
    Json next = record;
    if (plan == "scrub" || plan == "scrub_and_drop_blobs") next = scrub_identifiers(next, at);
    if (plan == "drop_blobs" || plan == "scrub_and_drop_blobs") {
        delete_all_blobs(tx, id);
        next = without_blobs(next, at);
    }
    tx.exec("UPDATE pull_requests SET record = ? WHERE id = ?", {lapilli::json::stringify(next), id});
    return plan;
}

/** Date.parse for the ISO form the header writes (YYYY-MM-DDTHH:MM:SS[.mmm]Z); NaN otherwise. */
double parse_iso_ms(std::string_view text) {
    auto digits = [&](std::size_t at, std::size_t count, int& out) {
        if (at + count > text.size()) return false;
        out = 0;
        for (std::size_t i = at; i < at + count; ++i) {
            if (text[i] < '0' || text[i] > '9') return false;
            out = out * 10 + (text[i] - '0');
        }
        return true;
    };
    int year = 0, month = 0, day = 0, hour = 0, minute = 0, second = 0, millis = 0;
    if (!digits(0, 4, year) || text.size() < 20 || text[4] != '-' || !digits(5, 2, month) || text[7] != '-'
        || !digits(8, 2, day) || text[10] != 'T' || !digits(11, 2, hour) || text[13] != ':' || !digits(14, 2, minute)
        || text[16] != ':' || !digits(17, 2, second)) {
        return std::nan("");
    }
    std::size_t at = 19;
    if (text[at] == '.') {
        std::size_t end = at + 1;
        while (end < text.size() && text[end] >= '0' && text[end] <= '9') ++end;
        if (end == at + 1) return std::nan("");
        std::string fraction(text.substr(at + 1, end - at - 1));
        fraction.resize(3, '0');
        millis = js::parse_integer<int>(fraction).value_or(0);
        at = end;
    }
    if (at + 1 != text.size() || text[at] != 'Z') return std::nan("");
    if (month < 1 || month > 12 || day < 1 || day > 31 || hour > 24 || minute > 59 || second > 59) return std::nan("");
    const int y = year - (month <= 2 ? 1 : 0);
    const int era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = static_cast<unsigned>(y - era * 400);
    const unsigned doy = (153u * static_cast<unsigned>(month + (month > 2 ? -3 : 9)) + 2u) / 5u + static_cast<unsigned>(day) - 1u;
    const unsigned doe = yoe * 365u + yoe / 4u - yoe / 100u + doy;
    const long long days = static_cast<long long>(era) * 146097 + static_cast<long long>(doe) - 719468;
    return static_cast<double>(((days * 24 + hour) * 60 + minute) * 60 + second) * 1000.0 + millis;
}

struct FileInfo {
    double size = 0;
    double birth_ms = 0;
    double modified_ms = 0;
};

std::optional<FileInfo> stat_file(const std::string& path) {
#ifdef _WIN32
    WIN32_FILE_ATTRIBUTE_DATA data{};
    if (!GetFileAttributesExW(lapilli::fs::from_utf8(path).c_str(), GetFileExInfoStandard, &data)) return std::nullopt;
    auto to_ms = [](const FILETIME& time) {
        const auto ticks = (static_cast<unsigned long long>(time.dwHighDateTime) << 32) | time.dwLowDateTime;
        return static_cast<double>(ticks) / 10000.0 - 11644473600000.0;
    };
    FileInfo info;
    info.size = static_cast<double>((static_cast<unsigned long long>(data.nFileSizeHigh) << 32) | data.nFileSizeLow);
    info.birth_ms = to_ms(data.ftCreationTime);
    info.modified_ms = to_ms(data.ftLastWriteTime);
    return info;
#else
    FileInfo info;
#if defined(__linux__) && defined(STATX_BTIME)
    struct statx sx {};
    if (::statx(AT_FDCWD, path.c_str(), 0, STATX_BASIC_STATS | STATX_BTIME, &sx) != 0) return std::nullopt;
    info.size = static_cast<double>(sx.stx_size);
    if (sx.stx_mask & STATX_BTIME) {
        info.birth_ms = static_cast<double>(sx.stx_btime.tv_sec) * 1000.0 + static_cast<double>(sx.stx_btime.tv_nsec) / 1e6;
    }
    info.modified_ms = static_cast<double>(sx.stx_mtime.tv_sec) * 1000.0 + static_cast<double>(sx.stx_mtime.tv_nsec) / 1e6;
#else
    struct stat st {};
    if (::stat(path.c_str(), &st) != 0) return std::nullopt;
    info.size = static_cast<double>(st.st_size);
#if defined(__APPLE__)
    info.birth_ms = static_cast<double>(st.st_birthtimespec.tv_sec) * 1000.0 + st.st_birthtimespec.tv_nsec / 1e6;
    info.modified_ms = static_cast<double>(st.st_mtimespec.tv_sec) * 1000.0 + st.st_mtimespec.tv_nsec / 1e6;
#else
    info.modified_ms = static_cast<double>(st.st_mtim.tv_sec) * 1000.0 + st.st_mtim.tv_nsec / 1e6;
#endif
#endif
    return info;
#endif
}

void append_text(const std::string& path, const std::string& text, bool owner_only) {
#ifdef _WIN32
    (void)owner_only;
    lapilli::fs::append_file(lapilli::fs::from_utf8(path), text, false);
#else
    const int fd = ::open(path.c_str(), O_WRONLY | O_APPEND | O_CREAT, owner_only ? 0600 : 0666);
    if (fd < 0) throw js::ThrownError("Error", "ENOENT: no such file or directory, open '" + path + "'");
    std::size_t written = 0;
    while (written < text.size()) {
        const auto n = ::write(fd, text.data() + written, text.size() - written);
        if (n <= 0) break;
        written += static_cast<std::size_t>(n);
    }
    ::close(fd);
#endif
}

std::string header(double now_ms) { return std::string(kHeaderPrefix) + iso(now_ms) + "\n"; }

} // namespace

std::string cutoff_iso(double now_ms, double days) { return iso(now_ms - days * kDayMs); }

Json retention_cutoffs(double now_ms, const RetentionDays& days) {
    Json cutoffs = Json::object();
    cutoffs["pullRequestBlobs"] = cutoff_iso(now_ms, days.pull_request_blobs);
    cutoffs["pullRequestIdentifiers"] = cutoff_iso(now_ms, days.pull_request_identifiers);
    cutoffs["pullRequestRecords"] = cutoff_iso(now_ms, days.pull_request_records);
    cutoffs["settledJobs"] = cutoff_iso(now_ms, days.settled_jobs);
    cutoffs["pushHandoffs"] = cutoff_iso(now_ms, days.push_handoffs);
    cutoffs["pushHandoffMarkers"] = cutoff_iso(now_ms, days.push_handoff_markers);
    cutoffs["workerLog"] = cutoff_iso(now_ms, days.worker_log);
    return cutoffs;
}

std::optional<std::string> pull_request_origin(const Json& record) {
    std::optional<std::string> last = iso_or_null(js::get(&record, "updatedAt"));
    if (!last) last = iso_or_null(js::get(&record, "createdAt"));
    const Json* status = js::get(&record, "status");
    if (js::equals(status, "merged")) {
        auto merged = iso_or_null(js::get(&record, "mergedAt"));
        return merged ? merged : last;
    }
    if (js::equals(status, "closed")) {
        auto closed = iso_or_null(js::get(&record, "closedAt"));
        return closed ? closed : last;
    }
    return last;
}

bool is_past(const std::optional<std::string>& origin, const Json& cutoff) {
    return origin && cutoff.is_string() && *origin < cutoff.get_ref<const std::string&>();
}

Json scrub_identifiers(const Json& record, const std::string& at) {
    Json scrubbed = js::spread_copy(record);
    for (const char* field : kIdentifierFields) {
        if (js::has_own(scrubbed, field)) scrubbed[field] = identifier_empty(field);
    }
    const Json* bypass = js::get(&scrubbed, "bypassMerge");
    if (js::truthy(bypass) && (bypass->is_object() || bypass->is_array())) {
        Json merged = js::spread_copy(*bypass);
        merged["actor"] = nullptr;
        scrubbed["bypassMerge"] = std::move(merged);
    }
    return with_retention_mark(scrubbed, "identifiersRemovedAt", at);
}

bool identifiers_removed(const Json& record) {
    return js::truthy(js::get(js::get(&record, kRetentionKey), "identifiersRemovedAt"));
}

Json without_blobs(const Json& record, const std::string& at) {
    Json rest = js::spread_copy(record);
    js::erase_key(rest, "anatomia");
    js::erase_key(rest, "reviewReport");
    if (js::has_own(rest, kReviewReportVersionKey)) rest[std::string(kReviewReportVersionKey)] = nullptr;
    return with_retention_mark(rest, "blobsRemovedAt", at);
}

std::string plan_pull_request(const Json& record, const Json& cutoffs, bool has_blobs_value) {
    const auto origin = pull_request_origin(record);
    if (is_past(origin, cutoffs.at("pullRequestRecords"))) return "delete";
    const bool scrub = is_past(origin, cutoffs.at("pullRequestIdentifiers")) && !identifiers_removed(record);
    const bool drop = is_past(origin, cutoffs.at("pullRequestBlobs"))
                      && (has_blobs_value || js::has_own(record, "anatomia") || js::has_own(record, "reviewReport"));
    if (scrub && drop) return "scrub_and_drop_blobs";
    if (scrub) return "scrub";
    if (drop) return "drop_blobs";
    return "";
}

Json plan_pull_request_retention(Executor& db, const Json& cutoffs) {
    Json counts = empty_counts();
    const auto blobs = pull_request_ids_with_blobs(db);
    for (const Row& row : db.query("SELECT id, record FROM pull_requests")) {
        count_plan(counts, plan_pull_request(js::parse_json(row.text("record")), cutoffs, blobs.count(row.text("id")) > 0));
    }
    counts["orphanBlobsDeleted"] = count_orphan_blobs(db);
    return counts;
}

Json apply_pull_request_retention(Db& db, const Json& cutoffs, const NowFn& now) {
    Json counts = empty_counts();
    const auto blobs = pull_request_ids_with_blobs(db);
    std::vector<std::string> candidates;
    for (const Row& row : db.query("SELECT id, record FROM pull_requests")) {
        const std::string id = row.text("id");
        if (!plan_pull_request(js::parse_json(row.text("record")), cutoffs, blobs.count(id) > 0).empty()) {
            candidates.push_back(id);
        }
    }
    for (const std::string& id : candidates) {
        count_plan(counts, db.transaction([&](Tx& tx) { return apply_plan(tx, id, cutoffs, now()); }));
    }
    counts["orphanBlobsDeleted"] = db.transaction([](Tx& tx) { return delete_orphan_blobs(tx); });
    return counts;
}

Json plan_queue_retention(Executor& db, const Json& cutoffs) {
    Json out = Json::object();
    out["jobsDeleted"] = count_where(db, "jobs", kSettledJobs, cutoffs.at("settledJobs"));
    out["handoffsCleared"] = count_where(db, "push_handoffs", kHandoffContent, cutoffs.at("pushHandoffs"));
    out["handoffMarkersDeleted"] = count_where(db, "push_handoffs", kHandoffMarkers, cutoffs.at("pushHandoffMarkers"));
    return out;
}

Json apply_queue_retention(Db& db, const Json& cutoffs) {
    ensure_push_handoff_table(db);
    std::int64_t jobs_deleted = 0;
    const Value settled_cutoff = bind_json(&cutoffs.at("settledJobs"), 1);
    for (;;) {
        struct Batch {
            std::int64_t removed = 0;
            std::size_t seen = 0;
        };
        const Batch batch = db.transaction(
            [&](Tx& tx) {
                const auto rows = tx.query(std::string("SELECT id FROM jobs WHERE ") + kSettledJobs + " ORDER BY id LIMIT ?",
                                           {settled_cutoff, kJobBatch});
                Batch out;
                for (const Row& row : rows) {
                    const Value& id = row.at("id");
                    tx.exec("DELETE FROM job_previous_reviews WHERE job_id = ?", {id});
                    out.removed += tx.exec("DELETE FROM jobs WHERE id = ?", {id}).changes;
                }
                out.seen = rows.size();
                return out;
            },
            TransactionMode::rows);
        jobs_deleted += batch.removed;
        if (static_cast<std::int64_t>(batch.seen) < kJobBatch) break;
    }
    const std::int64_t previous = db.transaction([](Tx& tx) { return drop_orphan_previous_reviews(tx); });
    Json out = Json::object();
    out["jobsDeleted"] = jobs_deleted;
    out["previousReviewsDeleted"] = previous;
    db.transaction([&](Tx& tx) {
        std::int64_t cleared = 0;
        for (const Row& row : tx.query(std::string("SELECT id FROM push_handoffs WHERE ") + kHandoffContent,
                                       {bind_json(&cutoffs.at("pushHandoffs"), 1)})) {
            const Value& id = row.at("id");
            Json document = Json::object();
            document["id"] = value_to_json(id);
            cleared += tx.exec("UPDATE push_handoffs SET document = ?, session_id = ?, detail = ? WHERE id = ?",
                               {lapilli::json::stringify(document), std::string(), std::string("{\"retention\":\"content_removed\"}"), id})
                           .changes;
        }
        const auto markers = tx.exec(std::string("DELETE FROM push_handoffs WHERE ") + kHandoffMarkers,
                                     {bind_json(&cutoffs.at("pushHandoffMarkers"), 1)});
        out["handoffsCleared"] = cleared;
        out["handoffMarkersDeleted"] = markers.changes;
    });
    return out;
}

void prepare_state_for_retention(const cli::Env& env, const std::string& path, const DbTarget& target) {
    LocalPrStoreOptions pr_options;
    pr_options.path = path;
    pr_options.database = target;
    LocalPrStore pull_requests(env, pr_options);
    JobStoreOptions job_options;
    job_options.path = path;
    job_options.database = target;
    JobStore jobs(env, job_options);
    try {
        pull_requests.ready();
        jobs.ready();
        auto ledger = PushHandoffStore::open(path, target);
        ledger->close();
    } catch (...) {
        pull_requests.close();
        jobs.close();
        throw;
    }
    pull_requests.close();
    jobs.close();
}

Json plan_retention(Db& db, double now_ms) {
    const Json cutoffs = retention_cutoffs(now_ms);
    Json out = Json::object();
    out["cutoffs"] = cutoffs;
    js::spread_into(out, plan_pull_request_retention(db, cutoffs));
    js::spread_into(out, plan_queue_retention(db, cutoffs));
    out["legacyBlobsToConvert"] = count_legacy_blobs(db);
    return out;
}

Json apply_retention(Db& db, double now_ms, const NowFn& now, long long max_convert_batches) {
    const Json cutoffs = retention_cutoffs(now_ms);
    const Json pull_requests = apply_pull_request_retention(db, cutoffs, now);
    const Json queue = apply_queue_retention(db, cutoffs);
    const LegacyConversion conversion = convert_legacy_blobs(db, max_convert_batches, now);
    set_meta(db, kRetentionLastSuccessKey, iso(now_ms));
    Json out = Json::object();
    js::spread_into(out, pull_requests);
    js::spread_into(out, queue);
    out["legacyBlobsConverted"] = conversion.converted;
    out["legacyBlobsRemaining"] = conversion.remaining;
    return out;
}

std::string describe_retention_result(const Json& result) {
    std::string out;
    for (auto it = result.begin(); it != result.end(); ++it) {
        if (it.key() == "cutoffs") continue;
        if (!out.empty()) out += " ";
        out += it.key() + "=" + js::to_string(&it.value());
    }
    return out;
}

std::optional<double> worker_log_segment_start(const std::string& path) {
    const auto info = stat_file(path);
    if (!info) return std::nullopt;
    std::string bytes(64, '\0');
    {
        std::ifstream in(lapilli::fs::from_utf8(path), std::ios::binary);
        if (!in) throw js::ThrownError("Error", "EACCES: permission denied, open '" + path + "'");
        in.read(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        bytes.resize(static_cast<std::size_t>(in.gcount()));
    }
    const std::string text = js::decode_utf8_lossy(bytes);
    const std::string prefix = kHeaderPrefix;
    if (text.rfind(prefix, 0) == 0) {
        const std::string rest = text.substr(prefix.size());
        const double parsed = parse_iso_ms(rest.substr(0, rest.find('\n')));
        if (std::isfinite(parsed)) return parsed;
    }
    return info->birth_ms > 0 ? info->birth_ms : info->modified_ms;
}

WorkerLogRotation rotate_worker_log(const std::string& path, double now_ms, double max_age_days, double max_bytes) {
    const auto info = stat_file(path);
    if (!info) {
        append_text(path, header(now_ms), true);
        return {};
    }
    std::string reason;
    if (*worker_log_segment_start(path) < now_ms - max_age_days * kDayMs) reason = "age";
    else if (max_bytes >= 0 && info->size > max_bytes) reason = "size";
    if (reason.empty()) return {};
    std::filesystem::resize_file(lapilli::fs::from_utf8(path), 0);
    append_text(path, header(now_ms), false);
    return {true, reason};
}

} // namespace revisor::store
