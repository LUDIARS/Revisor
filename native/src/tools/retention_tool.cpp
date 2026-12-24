// Domain: persistent-review-state
#include "tools/retention_tool.hpp"

#include "cli/context.hpp"
#include "cli/file_lock.hpp"
#include "cli/github_access.hpp"
#include "cli/push_guard.hpp"
#include "store/db_port.hpp"
#include "store/retention.hpp"
#include "store/revisor_db.hpp"

#include "lapilli/fs.hpp"
#include "lapilli/json.hpp"

#include <chrono>
#include <cmath>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>

namespace revisor::tools {
namespace {

using lapilli::Json;
namespace fs = std::filesystem;

class RetentionToolError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

constexpr std::string_view kUsage =
    "usage: node scripts/state-retention.mjs <report|apply|vacuum> --db <revisor.db> [options]\n"
    "  report                       count what the retention would remove and the table sizes (read only)\n"
    "  apply  --service-stopped     apply the retention and move every legacy blob to the compressed table\n"
    "  vacuum --service-stopped --backup <copy of revisor.db>\n"
    "                               compact the SQLite file (VACUUM); never run by Revisor itself\n"
    "  --now <ISO time>             evaluate the retention at this time (default: now)\n"
    "  --json                       print JSON";

struct Options {
    std::string command;
    std::optional<std::string> db;
    bool service_stopped = false;
    std::optional<std::string> backup;
    std::optional<std::string> now;
    bool json = false;
};

/** path.resolve: absolute, normalised, without a trailing separator. */
std::string resolve_path(const std::string& value) {
    fs::path path = fs::absolute(lapilli::fs::from_utf8(value)).lexically_normal();
    std::string text = lapilli::fs::to_utf8(path);
    while (text.size() > 1 && (text.back() == '/' || text.back() == '\\')
           && !(text.size() == 3 && text[1] == ':')) {
        text.pop_back();
    }
    return text;
}

std::int64_t days_from_civil(std::int64_t year, unsigned month, unsigned day) {
    year -= month <= 2 ? 1 : 0;
    const std::int64_t era = (year >= 0 ? year : year - 399) / 400;
    const auto yoe = static_cast<unsigned>(year - era * 400);
    const unsigned doy = (153 * (month + (month > 2 ? -3 : 9)) + 2) / 5 + day - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + static_cast<std::int64_t>(doe) - 719468;
}

int digits_at(std::string_view text, std::size_t at, std::size_t count) {
    if (at + count > text.size()) return -1;
    int value = 0;
    for (std::size_t index = 0; index < count; ++index) {
        const char c = text[at + index];
        if (c < '0' || c > '9') return -1;
        value = value * 10 + (c - '0');
    }
    return value;
}

/**
 * Date.parse for the ISO forms the tool takes: YYYY-MM-DD (UTC) and
 * YYYY-MM-DDTHH:MM[:SS[.fff]] with Z or a ±HH:MM offset. Anything else is refused.
 */
std::optional<double> parse_iso_millis(std::string_view text) {
    const int year = digits_at(text, 0, 4);
    if (year < 0 || text.size() < 10 || text[4] != '-' || text[7] != '-') return std::nullopt;
    const int month = digits_at(text, 5, 2);
    const int day = digits_at(text, 8, 2);
    if (month < 1 || month > 12 || day < 1 || day > 31) return std::nullopt;
    const std::int64_t days = days_from_civil(year, static_cast<unsigned>(month), static_cast<unsigned>(day));
    if (text.size() == 10) return static_cast<double>(days) * 86'400'000.0;
    if (text[10] != 'T' && text[10] != 't') return std::nullopt;
    const int hour = digits_at(text, 11, 2);
    if (hour < 0 || hour > 24 || text.size() < 16 || text[13] != ':') return std::nullopt;
    const int minute = digits_at(text, 14, 2);
    if (minute < 0 || minute > 59) return std::nullopt;
    std::size_t at = 16;
    int second = 0;
    double fraction = 0;
    if (at < text.size() && text[at] == ':') {
        second = digits_at(text, at + 1, 2);
        if (second < 0 || second > 59) return std::nullopt;
        at += 3;
        if (at < text.size() && text[at] == '.') {
            std::size_t count = 0;
            double scale = 100;
            while (at + 1 + count < text.size() && text[at + 1 + count] >= '0' && text[at + 1 + count] <= '9') {
                if (count < 3) fraction += (text[at + 1 + count] - '0') * scale;
                scale /= 10;
                ++count;
            }
            if (count == 0) return std::nullopt;
            at += 1 + count;
        }
    }
    if (hour == 24 && (minute != 0 || second != 0 || fraction != 0)) return std::nullopt;
    double offset_minutes = 0;
    if (at == text.size()) return std::nullopt; // a local time: not taken here
    if (text[at] == 'Z' || text[at] == 'z') {
        ++at;
    } else if (text[at] == '+' || text[at] == '-') {
        const int sign = text[at] == '-' ? -1 : 1;
        const int offset_hours = digits_at(text, at + 1, 2);
        std::size_t next = at + 3;
        if (next < text.size() && text[next] == ':') ++next;
        const int offset_mins = digits_at(text, next, 2);
        if (offset_hours < 0 || offset_hours > 23 || offset_mins < 0 || offset_mins > 59) return std::nullopt;
        offset_minutes = sign * (offset_hours * 60 + offset_mins);
        at = next + 2;
    } else {
        return std::nullopt;
    }
    if (at != text.size()) return std::nullopt;
    return static_cast<double>(days) * 86'400'000.0 + ((hour * 60.0 + minute - offset_minutes) * 60.0 + second) * 1000.0
           + fraction;
}

Options parse_args(const std::vector<std::string>& args) {
    if (args.empty() || (args[0] != "report" && args[0] != "apply" && args[0] != "vacuum")) {
        throw RetentionToolError(std::string(kUsage));
    }
    Options options;
    options.command = args[0];
    for (std::size_t index = 1; index < args.size(); ++index) {
        const std::string& argument = args[index];
        auto value = [&]() -> std::string {
            if (index + 1 >= args.size() || args[index + 1].rfind("--", 0) == 0) {
                throw RetentionToolError(argument + " needs a value.\n" + std::string(kUsage));
            }
            return args[++index];
        };
        if (argument == "--db") options.db = resolve_path(value());
        else if (argument == "--backup") options.backup = resolve_path(value());
        else if (argument == "--now") options.now = value();
        else if (argument == "--service-stopped") options.service_stopped = true;
        else if (argument == "--json") options.json = true;
        else throw RetentionToolError("Unknown option " + argument + ".\n" + std::string(kUsage));
    }
    if (!options.db) {
        throw RetentionToolError("--db is required (the tool never opens a default database).\n" + std::string(kUsage));
    }
    if (options.now && !parse_iso_millis(*options.now)) throw RetentionToolError("--now must be an ISO time.");
    if (options.command != "report" && !options.service_stopped) {
        throw RetentionToolError(options.command
                                 + " changes the database: stop the Revisor service, then pass --service-stopped.");
    }
    if (options.command == "vacuum" && !options.backup) {
        throw RetentionToolError("vacuum needs --backup <file>: take a copy of the stopped database first.");
    }
    return options;
}

std::int64_t file_size(const std::string& path) {
    std::error_code error;
    const auto size = fs::file_size(path, error);
    return error ? 0 : static_cast<std::int64_t>(size);
}

bool exists(const std::string& path) {
    std::error_code error;
    return fs::exists(path, error);
}

bool is_sqlite_file(const std::string& path) {
    std::ifstream file(path, std::ios::binary);
    char header[15] = {};
    file.read(header, sizeof header);
    return file.gcount() == static_cast<std::streamsize>(sizeof header)
           && std::string_view(header, sizeof header) == "SQLite format 3";
}

void assert_no_worker(const std::string& db) {
    if (cli::is_lock_held(db + ".worker")) {
        throw RetentionToolError("A review worker is running; stop the Revisor service first.");
    }
}

constexpr std::string_view kReadOnlyShapes[][2] = {
    {"pull_request_blobs",
     "CREATE TEMP TABLE pull_request_blobs (pull_request_id TEXT, kind TEXT, attempt_id TEXT, encoding TEXT, "
     "sha256 TEXT, raw_bytes INTEGER, stored_bytes INTEGER, body BLOB, updated_at TEXT)"},
    {"push_handoffs",
     "CREATE TEMP TABLE push_handoffs (id TEXT, digest TEXT, document TEXT, session_id TEXT, status TEXT, "
     "detail TEXT, updated_at TEXT)"},
    {"job_previous_reviews",
     "CREATE TEMP TABLE job_previous_reviews (job_id TEXT, local_pr_id TEXT, attempt_id TEXT, created_at TEXT, "
     "record TEXT)"},
    {"pull_request_anatomia", "CREATE TEMP TABLE pull_request_anatomia (id TEXT, record TEXT)"},
    {"pull_request_review_reports", "CREATE TEMP TABLE pull_request_review_reports (id TEXT, record TEXT)"},
};

void fill_missing_shapes(store::Db& db) {
    for (const auto& [table, statement] : kReadOnlyShapes) {
        const auto present = store::query_one(
            db, "SELECT 1 AS present FROM sqlite_master WHERE type = 'table' AND name = ?", {std::string(table)});
        if (!present) db.exec(statement);
    }
}

Json table_sizes(store::Db& db) {
    Json sizes = Json::object();
    for (const char* table : {"pull_requests", "jobs", "job_previous_reviews", "push_handoffs",
                              "pull_request_anatomia", "pull_request_review_reports"}) {
        const std::string column = std::string(table) == "push_handoffs" ? "document" : "record";
        const auto row = store::query_one(db, "SELECT count(*) AS count, COALESCE(sum(length(" + column
                                                  + ")), 0) AS bytes FROM " + table);
        Json entry = Json::object();
        entry["rows"] = row->integer("count");
        entry["bytes"] = row->integer("bytes");
        sizes[table] = std::move(entry);
    }
    const auto blobs = store::query_one(db, "SELECT count(*) AS count, COALESCE(sum(stored_bytes), 0) AS stored,"
                                            " COALESCE(sum(raw_bytes), 0) AS raw FROM pull_request_blobs");
    Json entry = Json::object();
    entry["rows"] = blobs->integer("count");
    entry["bytes"] = blobs->integer("stored");
    entry["rawBytes"] = blobs->integer("raw");
    sizes["pull_request_blobs"] = std::move(entry);
    return sizes;
}

Json sqlite_file_report(store::Db& db, const std::string& path) {
    const std::int64_t page_size = store::query_one(db, "PRAGMA page_size")->integer("page_size");
    const std::int64_t free_pages = store::query_one(db, "PRAGMA freelist_count")->integer("freelist_count");
    Json file = Json::object();
    file["fileBytes"] = file_size(path);
    file["walBytes"] = file_size(path + "-wal");
    file["freeBytes"] = page_size * free_pages;
    return file;
}

std::string iso(double ms) { return cli::iso_time(static_cast<long long>(std::floor(ms))); }

Json report(const Options& options, const store::DbTarget& target, double now_ms) {
    if (!exists(*options.db)) throw RetentionToolError("The database file does not exist.");
    auto db = store::open_revisor_db(*options.db, target, true);
    fill_missing_shapes(*db);
    Json plan = store::plan_retention(*db, now_ms);
    Json out = Json::object();
    out["command"] = "report";
    out["at"] = iso(now_ms);
    out["cutoffs"] = plan["cutoffs"];
    plan.erase("cutoffs");
    out["wouldRemove"] = std::move(plan);
    out["tables"] = table_sizes(*db);
    out["file"] = sqlite_file_report(*db, *options.db);
    db->close();
    return out;
}

Json apply(const Options& options, const cli::Env& env, const store::DbTarget& target, double now_ms) {
    assert_no_worker(*options.db);
    if (!exists(*options.db)) throw RetentionToolError("The database file does not exist.");
    store::prepare_state_for_retention(env, *options.db, target);
    auto db = store::open_revisor_db(*options.db, target);
    const Json removed = store::apply_retention(*db, now_ms, cli::now_iso);
    bool rotated = false;
    if (!cli::is_lock_held(*options.db + ".worker")) {
        rotated = store::rotate_worker_log(*options.db + ".worker.log", now_ms).rotated;
    }
    Json out = Json::object();
    out["command"] = "apply";
    out["at"] = iso(now_ms);
    out["removed"] = removed;
    out["workerLogRotated"] = rotated;
    out["tables"] = table_sizes(*db);
    out["file"] = sqlite_file_report(*db, *options.db);
    db->close();
    return out;
}

Json vacuum(const Options& options, const store::DbTarget& target) {
    assert_no_worker(*options.db);
    if (!exists(*options.db)) throw RetentionToolError("The database file does not exist.");
    const std::string& backup = *options.backup;
    if (backup == *options.db || backup.rfind(*options.db + "-", 0) == 0) {
        throw RetentionToolError("--backup must be a separate copy, not the database or its WAL.");
    }
    if (!exists(backup) || file_size(backup) == 0 || !is_sqlite_file(backup)) {
        throw RetentionToolError("--backup is not a SQLite copy of the database; take the backup first.");
    }
    auto db = store::open_revisor_db(*options.db, target);
    Json out = Json::object();
    out["command"] = "vacuum";
    out["before"] = sqlite_file_report(*db, *options.db);
    db->query("PRAGMA wal_checkpoint(TRUNCATE)");
    db->exec("VACUUM");
    db->query("PRAGMA wal_checkpoint(TRUNCATE)");
    out["after"] = sqlite_file_report(*db, *options.db);
    db->close();
    return out;
}

/** formatRetentionResult: one "a.b: value" line per number. */
void lines(const Json& value, const std::string& prefix, std::string& out) {
    for (const auto& [key, item] : value.items()) {
        if (item.is_object() || item.is_array()) {
            lines(item, prefix + key + ".", out);
            continue;
        }
        if (!out.empty()) out += '\n';
        out += prefix + key + ": " + (item.is_string() ? item.get<std::string>() : lapilli::json::stringify(item));
    }
}

} // namespace

int run_retention_tool(const std::vector<std::string>& args) {
    try {
        const Options options = parse_args(args);
        const cli::Env env = cli::Env::current();
        const store::DbTarget target = store::resolve_db_target(env);
        const double now_ms = options.now ? *parse_iso_millis(*options.now)
                                          : static_cast<double>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                                                    std::chrono::system_clock::now().time_since_epoch())
                                                                    .count());
        const Json result = options.command == "report"  ? report(options, target, now_ms)
                            : options.command == "apply" ? apply(options, env, target, now_ms)
                                                         : vacuum(options, target);
        if (options.json) {
            std::cout << result.dump(2) << '\n';
        } else {
            std::string out;
            lines(result, "", out);
            std::cout << out << '\n';
        }
        return 0;
    } catch (const RetentionToolError& error) {
        std::cerr << error.what() << '\n';
        return 1;
    } catch (const std::exception& error) {
        std::cerr << "state-retention failed: " << error.what() << '\n';
        return 1;
    }
}

} // namespace revisor::tools
