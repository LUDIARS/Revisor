// Domain: native-parity
#include "tools/shadow_command.hpp"

#include "cli/context.hpp"
#include "common/js_ops.hpp"
#include "lapilli/fs.hpp"
#include "service/review_context.hpp"
#include "store/revisor_db.hpp"
#include "store/state_store.hpp"
#include "tools/worker_command.hpp"
#include "worker/local_reporter.hpp"
#include "worker/review_worker.hpp"
#include "worker/workspace.hpp"

#include <sqlite3.h>

#include <algorithm>
#include <filesystem>
#include <iostream>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

namespace revisor::tools {

namespace {

using lapilli::Json;
namespace stdfs = std::filesystem;


class ShadowError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

std::string join_path(const std::string& base, const std::string& name) {
    return lapilli::fs::to_utf8(lapilli::fs::from_utf8(base) / lapilli::fs::from_utf8(name));
}

std::string absolute_path(const std::string& path) {
    return lapilli::fs::to_utf8(stdfs::absolute(lapilli::fs::from_utf8(path)).lexically_normal());
}

struct Paths {
    std::string work;
    std::string db;
    std::string state;
    std::string logs;
    std::string checkouts;
    std::string baseline;
    std::string report;
};

Paths paths_for(const std::string& work) {
    Paths out;
    out.work = absolute_path(work);
    out.db = join_path(out.work, "revisor.db");
    out.state = join_path(out.work, "revisor.state.json");
    out.logs = join_path(out.work, "logs");
    out.checkouts = join_path(out.work, "checkouts");
    out.baseline = join_path(out.work, "baseline.json");
    out.report = join_path(out.work, "report.json");
    return out;
}

/**
 * Points this process (and every child it starts) at the copy: the copy's DB and legacy paths, SQLite
 * only, no KVS or dual write, no publishing and the service log in the work directory.
 */
cli::Env enter_shadow_env(const Paths& paths, const std::optional<std::string>& role) {
    cli::set_process_env("REVISOR_DB_PATH", paths.db);
    cli::set_process_env("REVISOR_STATE_PATH", paths.state);
    cli::set_process_env("REVISOR_DB_BACKEND", std::string("sqlite"));
    cli::set_process_env("REVISOR_LOG_DIR", paths.logs);
    // The merge repositories stay in the work directory too: a mergeRepositoriesRoot setting (or the
    // variable itself) would otherwise put the copy's clones beside production's.
    cli::set_process_env("REVISOR_MERGE_REPOSITORIES_ROOT", join_path(paths.work, "merge-repositories"));
    for (const char* name : {"REVISOR_DATABASE_URL", "REVISOR_DB_DUAL_WRITE", "REVISOR_KVS", "REVISOR_KVS_URL",
                             "REVISOR_PUBLISHING", "REVISOR_BRANCH_PUBLISHING", "REVISOR_WORKER_READY_FILE"}) {
        cli::set_process_env(name, std::nullopt);
    }
    cli::set_process_env("REVISOR_DB_ROLE", role);
    return cli::Env::current();
}

std::vector<std::string> values_of(const std::vector<std::string>& args, const std::string& name) {
    std::vector<std::string> out;
    for (std::size_t i = 0; i < args.size(); ++i) {
        if (args[i] != name) continue;
        if (i + 1 >= args.size() || args[i + 1].rfind("--", 0) == 0) throw ShadowError(name + " needs a value.");
        out.push_back(args[++i]);
    }
    return out;
}

std::string single_value(const std::vector<std::string>& args, const std::string& name, bool required) {
    const std::vector<std::string> values = values_of(args, name);
    if (values.size() > 1) throw ShadowError(name + " may be given only once.");
    if (values.empty()) {
        if (required) throw ShadowError(name + " is required.");
        return "";
    }
    return values.front();
}

void reject_unknown(const std::vector<std::string>& args, const std::set<std::string>& known) {
    for (std::size_t i = 0; i < args.size(); i += 2) {
        if (known.count(args[i]) == 0) throw ShadowError("Unknown argument '" + args[i] + "'.");
    }
}

Json read_json_file(const std::string& path) {
    if (!cli::exists(path)) throw ShadowError(path + " was not found; run `shadow prepare` first.");
    return cli::parse_js_json(cli::read_text_file(path));
}

void write_json_file(const std::string& path, const Json& value) {
    lapilli::fs::write_file(lapilli::fs::from_utf8(path), value.dump(2) + "\n", true);
}

/** Copies the state DB with SQLite's online backup; the source is opened read-only. */
void copy_state_db(const std::string& source, const std::string& target) {
    sqlite3* from = nullptr;
    sqlite3* to = nullptr;
    struct Closer {
        sqlite3*& from;
        sqlite3*& to;
        ~Closer() {
            if (from != nullptr) sqlite3_close(from);
            if (to != nullptr) sqlite3_close(to);
        }
    } closer{from, to};
    if (sqlite3_open_v2(source.c_str(), &from, SQLITE_OPEN_READONLY, nullptr) != SQLITE_OK) {
        throw ShadowError("Cannot open the source state DB read-only: " + std::string(sqlite3_errmsg(from)));
    }
    if (sqlite3_open_v2(target.c_str(), &to, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr) != SQLITE_OK) {
        throw ShadowError("Cannot create the copy: " + std::string(sqlite3_errmsg(to)));
    }
    sqlite3_busy_timeout(from, 30'000);
    sqlite3_backup* backup = sqlite3_backup_init(to, "main", from, "main");
    if (backup == nullptr) throw ShadowError("Cannot copy the state DB: " + std::string(sqlite3_errmsg(to)));
    int rc = SQLITE_OK;
    do {
        rc = sqlite3_backup_step(backup, -1);
        if (rc == SQLITE_BUSY || rc == SQLITE_LOCKED) sqlite3_sleep(100);
    } while (rc == SQLITE_OK || rc == SQLITE_BUSY || rc == SQLITE_LOCKED);
    sqlite3_backup_finish(backup);
    if (rc != SQLITE_DONE) throw ShadowError("Copying the state DB failed: " + std::string(sqlite3_errstr(rc)));
}

std::string text_of(const Json& value, const char* key) {
    const Json* found = js::get(&value, key);
    return found != nullptr && found->is_string() ? found->get<std::string>() : "";
}

std::string directory_name(const std::string& repository) {
    std::string out;
    for (const char c : repository) {
        const bool safe = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.'
                          || c == '-' || c == '_';
        out.push_back(safe ? c : '_');
    }
    if (out.empty() || out == "." || out == "..") out = "repository";
    return out;
}

bool commit_exists(const std::string& root, const std::string& sha) {
    try {
        worker::git(root, {"cat-file", "-e", sha + "^{commit}"});
        return true;
    } catch (const std::exception&) {
        return false;
    }
}

/** The tracked files the source checkout keeps with skip-worktree (.revisor-version above all). */
std::vector<std::string> skip_worktree_files(const std::string& root) {
    std::vector<std::string> out;
    const std::string listed = worker::git(root, {"ls-files", "-v", "-z"});
    std::size_t start = 0;
    while (start < listed.size()) {
        std::size_t end = listed.find('\0', start);
        if (end == std::string::npos) end = listed.size();
        const std::string entry = listed.substr(start, end - start);
        if (entry.size() > 2 && entry[0] == 'S' && entry[1] == ' ') out.push_back(entry.substr(2));
        start = end + 1;
    }
    return out;
}

struct Selected {
    Json record;
    bool merged = false;
};

/** Clones one registered checkout into the work directory with the refs the selected PRs need. */
std::string clone_checkout(const std::string& checkouts, const Json& repository, const std::vector<Selected>& prs,
                           Json& skipped, std::vector<std::string>& ready) {
    const std::string name = text_of(repository, "repository");
    const std::string source = text_of(repository, "rootPath");
    if (source.empty() || !cli::exists(source)) throw ShadowError("The checkout of '" + name + "' was not found.");
    const std::string target = join_path(checkouts, directory_name(name));
    stdfs::create_directories(lapilli::fs::from_utf8(checkouts));
    worker::git(checkouts, {"clone", "--quiet", "--shared", "--no-checkout", source, target}, 600'000);
    worker::git(target, {"fetch", "--quiet", "--no-tags", "--update-head-ok", source, "+refs/heads/*:refs/heads/*"},
                600'000);
    std::string checkout_ref;
    for (const Selected& pr : prs) {
        const std::string id = text_of(pr.record, "id");
        const std::string head_ref = text_of(pr.record, "headRef");
        const std::string base_ref = text_of(pr.record, "baseRef");
        const std::string head_sha = text_of(pr.record, "headSha");
        auto skip = [&](const std::string& reason) {
            Json entry = Json::object();
            entry["id"] = id;
            entry["reason"] = reason;
            skipped.push_back(entry);
        };
        worker::assert_safe_ref(head_ref, "head_ref");
        worker::assert_safe_ref(base_ref, "base_ref");
        if (head_sha.empty() || !commit_exists(target, head_sha)) {
            skip("The reviewed head commit is no longer in the checkout.");
            continue;
        }
        worker::git(target, {"update-ref", "refs/heads/" + head_ref, head_sha});
        if (pr.merged) {
            // After the merge the base contains the head: put the base back where the review saw it.
            const std::string merge_base = text_of(pr.record, "mergeBaseSha");
            if (merge_base.empty() || !commit_exists(target, merge_base)) {
                skip("A merged PR without its merge base commit cannot be reviewed again.");
                continue;
            }
            worker::git(target, {"update-ref", "refs/heads/" + base_ref, merge_base});
        }
        if (checkout_ref.empty()) checkout_ref = base_ref;
        ready.push_back(id);
    }
    if (!checkout_ref.empty()) worker::git(target, {"checkout", "--quiet", "--force", checkout_ref}, 600'000);
    for (const std::string& file : skip_worktree_files(source)) {
        const stdfs::path from = lapilli::fs::from_utf8(source) / lapilli::fs::from_utf8(file);
        const stdfs::path to = lapilli::fs::from_utf8(target) / lapilli::fs::from_utf8(file);
        std::error_code code;
        if (stdfs::is_regular_file(from, code)) {
            stdfs::create_directories(to.parent_path(), code);
            stdfs::copy_file(from, to, stdfs::copy_options::overwrite_existing, code);
        }
        try {
            worker::git(target, {"update-index", "--skip-worktree", "--", file});
        } catch (const std::exception&) {
            // A file the clone does not track at this commit keeps no flag.
        }
    }
    return target;
}

service::ReviewContextOptions quiet_context(const cli::Env& env) {
    service::ReviewContextOptions options;
    options.env = env;
    options.cwd = lapilli::fs::to_utf8(stdfs::current_path());
    options.quiet = true;
    return options;
}

int prepare(const std::vector<std::string>& args) {
    reject_unknown(args, {"--work", "--pr", "--source-db"});
    const Paths paths = paths_for(single_value(args, "--work", true));
    const std::vector<std::string> ids = values_of(args, "--pr");
    if (ids.empty()) throw ShadowError("At least one --pr is required.");
    std::string source = single_value(args, "--source-db", false);
    if (source.empty()) source = store::resolve_state_anchor_path(cli::Env::current());
    source = absolute_path(source);
    if (!cli::exists(source)) throw ShadowError("The source state DB '" + source + "' was not found.");

    const stdfs::path work = lapilli::fs::from_utf8(paths.work);
    std::error_code code;
    if (stdfs::exists(work, code) && !stdfs::is_empty(work, code)) {
        throw ShadowError("The work directory '" + paths.work + "' is not empty; give a new one.");
    }
    if (absolute_path(source) == paths.db) throw ShadowError("The source state DB is inside the work directory.");
    stdfs::create_directories(work);
    copy_state_db(source, paths.db);

    const cli::Env env = enter_shadow_env(paths, std::nullopt);
    store::declare_process_db_role(store::DbRole::server);
    service::ReviewContext context(quiet_context(env));
    store::LocalPrStore& state = context.store();
    state.ready();
    context.jobs().ready();

    std::map<std::string, std::vector<Selected>> by_repository;
    std::vector<std::string> order;
    for (const std::string& id : ids) {
        const Json record = state.get_pull_request(Json(id));
        if (!record.is_object()) throw ShadowError("Local PR '" + id + "' was not found in the copy.");
        const std::string status = text_of(record, "status");
        if (status != "open" && status != "merged") {
            throw ShadowError("Local PR '" + id + "' is " + status + "; only open or merged PRs can be reviewed again.");
        }
        const std::string repository = text_of(record, "repository");
        if (by_repository.count(repository) == 0) order.push_back(repository);
        for (const Selected& other : by_repository[repository]) {
            if (text_of(other.record, "id") == id) throw ShadowError("Local PR '" + id + "' is given twice.");
        }
        by_repository[repository].push_back(Selected{record, status == "merged"});
    }
    for (const auto& [repository, prs] : by_repository) {
        const bool any_merged = std::any_of(prs.begin(), prs.end(), [](const Selected& pr) { return pr.merged; });
        if (any_merged && prs.size() > 1) {
            throw ShadowError("A merged PR must be the only PR given from '" + repository
                              + "' (its base is put back to before the merge).");
        }
    }

    Json baseline = Json::object();
    baseline["preparedAt"] = worker::iso_now();
    baseline["sourceDb"] = source;
    baseline["pullRequests"] = Json::array();
    Json skipped = Json::array();
    std::vector<std::string> ready;
    for (const std::string& repository : order) {
        const Json record = state.get_repository(Json(repository));
        if (!record.is_object()) throw ShadowError("Repository '" + repository + "' is not registered in the copy.");
        const std::string clone = clone_checkout(paths.checkouts, record, by_repository[repository], skipped, ready);
        Json registration = Json::object();
        registration["repository"] = repository;
        registration["rootPath"] = clone;
        state.register_repository(registration);
        for (const Selected& pr : by_repository[repository]) {
            Json entry = Json::object();
            entry["id"] = js::get(&pr.record, "id") != nullptr ? *js::get(&pr.record, "id") : Json(nullptr);
            entry["repository"] = repository;
            entry["status"] = text_of(pr.record, "status");
            entry["record"] = pr.record;
            baseline["pullRequests"].push_back(entry);
        }
    }

    Json queued = Json::array();
    for (const std::string& id : ready) {
        // Nothing of the Node review may be reused: the C++ worker reviews from scratch.
        Json patch = worker::pending_review_projection();
        patch["status"] = "open";
        state.update_pull_request(Json(id), patch);
        Json options = Json::object();
        options["force"] = true;
        try {
            context.service().retry_pull_request(Json(id), options);
            queued.push_back(id);
        } catch (const std::exception& error) {
            Json entry = Json::object();
            entry["id"] = id;
            entry["reason"] = std::string("Queueing failed: ") + error.what();
            skipped.push_back(entry);
        }
    }
    baseline["queued"] = queued;
    baseline["skipped"] = skipped;
    write_json_file(paths.baseline, baseline);
    context.close();

    Json summary = Json::object();
    summary["work"] = paths.work;
    summary["queued"] = queued;
    summary["skipped"] = skipped;
    std::cout << summary.dump(2) << "\n" << std::flush;
    return 0;
}

int run(const std::vector<std::string>& args) {
    reject_unknown(args, {"--work"});
    const Paths paths = paths_for(single_value(args, "--work", true));
    if (!cli::exists(paths.db) || !cli::exists(paths.baseline)) {
        throw ShadowError("'" + paths.work + "' is not a prepared shadow work directory.");
    }
    const cli::Env env = enter_shadow_env(paths, std::string("worker"));
    return drain_review_queue(env, true);
}

Json status_of(const Json* value) {
    if (value == nullptr || value->is_null()) return Json(nullptr);
    if (value->is_object()) {
        const Json* status = js::get(value, "status");
        return status != nullptr ? *status : Json("present");
    }
    return *value;
}

Json ci_of(const Json* value) {
    Json out = Json::array();
    if (value == nullptr || !value->is_array()) return out;
    for (const Json& item : *value) {
        Json entry = Json::object();
        entry["name"] = js::get(&item, "name") != nullptr ? *js::get(&item, "name") : Json(nullptr);
        const Json* conclusion = js::get(&item, "conclusion");
        if (conclusion == nullptr || conclusion->is_null()) conclusion = js::get(&item, "status");
        entry["conclusion"] = conclusion != nullptr ? *conclusion : Json(nullptr);
        out.push_back(entry);
    }
    return out;
}

/** The parts of a review the comparison looks at. */
Json verdict_of(const Json& record) {
    Json out = Json::object();
    out["checkStatus"] = js::get(&record, "checkStatus") != nullptr ? *js::get(&record, "checkStatus") : Json(nullptr);
    out["reviewedHeadSha"] =
        js::get(&record, "reviewedHeadSha") != nullptr ? *js::get(&record, "reviewedHeadSha") : Json(nullptr);
    out["ci"] = ci_of(js::get(&record, "ci"));
    const Json* reasons = js::get(&record, "reasons");
    out["reasons"] = reasons != nullptr && reasons->is_array() ? static_cast<double>(reasons->size()) : 0.0;
    out["leakage"] = status_of(js::get(&record, "leakage"));
    out["security"] = status_of(js::get(&record, "security"));
    return out;
}

bool review_finished(const Json& check_status) {
    return check_status.is_string() && check_status != "queued" && check_status != "running";
}

int compare(const std::vector<std::string>& args) {
    reject_unknown(args, {"--work"});
    const Paths paths = paths_for(single_value(args, "--work", true));
    const Json baseline = read_json_file(paths.baseline);
    if (!cli::exists(paths.db)) throw ShadowError("'" + paths.work + "' is not a prepared shadow work directory.");
    const cli::Env env = enter_shadow_env(paths, std::nullopt);
    store::declare_process_db_role(store::DbRole::server);
    service::ReviewContext context(quiet_context(env));
    store::LocalPrStore& state = context.store();
    state.ready();

    std::set<std::string> queued;
    if (const Json* list = js::get(&baseline, "queued"); list != nullptr && list->is_array()) {
        for (const Json& id : *list) queued.insert(js::to_string(&id));
    }
    Json rows = Json::array();
    int same = 0;
    int different = 0;
    int pending = 0;
    if (const Json* list = js::get(&baseline, "pullRequests"); list != nullptr && list->is_array()) {
        for (const Json& entry : *list) {
            const std::string id = text_of(entry, "id");
            if (queued.count(id) == 0) continue;
            const Json* node_record = js::get(&entry, "record");
            const Json node = verdict_of(node_record != nullptr ? *node_record : Json::object());
            const Json current = state.get_pull_request(Json(id));
            Json native = verdict_of(current.is_object() ? current : Json::object());
            Json row = Json::object();
            row["id"] = id;
            row["repository"] = text_of(entry, "repository");
            row["node"] = node;
            row["native"] = native;
            Json differences = Json::array();
            if (!review_finished(native["checkStatus"])) {
                row["result"] = "pending";
                ++pending;
            } else {
                for (const auto& [key, value] : node.items())
                    if (native[key] != value) differences.push_back(key);
                const bool same_verdict = native["checkStatus"] == node["checkStatus"];
                row["result"] = same_verdict ? "same" : "different";
                if (same_verdict) ++same;
                else ++different;
            }
            row["differences"] = differences;
            rows.push_back(row);
        }
    }
    context.close();

    Json report = Json::object();
    report["comparedAt"] = worker::iso_now();
    Json totals = Json::object();
    totals["same"] = same;
    totals["different"] = different;
    totals["pending"] = pending;
    totals["skipped"] = js::get(&baseline, "skipped") != nullptr && js::get(&baseline, "skipped")->is_array()
                            ? static_cast<int>(js::get(&baseline, "skipped")->size())
                            : 0;
    report["totals"] = totals;
    report["pullRequests"] = rows;
    write_json_file(paths.report, report);
    std::cout << report.dump(2) << "\n" << std::flush;
    return different == 0 ? 0 : 3;
}

} // namespace

int run_shadow_command(const std::vector<std::string>& args) {
    if (args.empty()) {
        std::cerr << "usage: revisor-native shadow prepare --work DIR --pr ID [--pr ID...] [--source-db PATH]"
                     " | run --work DIR | compare --work DIR\n";
        return 2;
    }
    const std::vector<std::string> rest(args.begin() + 1, args.end());
    try {
        if (args[0] == "prepare") return prepare(rest);
        if (args[0] == "run") return run(rest);
        if (args[0] == "compare") return compare(rest);
        std::cerr << "Error: unknown shadow command '" << args[0] << "'.\n";
        return 2;
    } catch (const std::exception& error) {
        std::cerr << "Error: " << error.what() << '\n';
        return 1;
    }
}

} // namespace revisor::tools
