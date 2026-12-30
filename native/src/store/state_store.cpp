// Domain: persistent-review-state
#include "store/state_store.hpp"

#include "cli/config_store.hpp"
#include "cli/context.hpp"
#include "cli/file_lock.hpp"
#include "cli/github_access.hpp"
#include "common/js_json.hpp"
#include "common/js_ops.hpp"
#include "common/js_string.hpp"
#include "common/js_value.hpp"
#include "common/node_path.hpp"
#include "logic/local_contracts.hpp"

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <set>

namespace revisor::store {

namespace {

constexpr std::string_view kStatePathEnv = "REVISOR_STATE_PATH";
constexpr std::string_view kLegacyStateFile = "revisor.state.json";
constexpr std::size_t kMaxPullRequestEvents = 50;

[[noreturn]] void revisor_error(const std::string& message) { throw js::ThrownError("RevisorError", message); }

/** `value.toLowerCase()` with the TypeError V8 throws for a value that is not a string. */
std::string lower(const Json* value) {
    if (js::nullish(value)) {
        js::throw_type_error("Cannot read properties of " + std::string(value == nullptr ? "undefined" : "null")
                             + " (reading 'toLowerCase')");
    }
    if (!value->is_string()) js::throw_type_error("toLowerCase is not a function");
    return js::to_lower_case(value->get_ref<const std::string&>());
}

/** `left.localeCompare(right)`. */
int locale_compare(const Json* left, const Json* right) {
    if (js::nullish(left)) {
        js::throw_type_error("Cannot read properties of " + std::string(left == nullptr ? "undefined" : "null")
                             + " (reading 'localeCompare')");
    }
    if (!left->is_string()) js::throw_type_error("localeCompare is not a function");
    return js::locale_compare(left->get_ref<const std::string&>(), js::to_string(right));
}

/** `object[key] = value` where an undefined value leaves the key out of the JSON. */
void assign(Json& object, const char* key, const Json* value) {
    if (value == nullptr) js::erase_key(object, key);
    else object[key] = *value;
}

/** A value bound where Node binds a property that must be present (undefined throws). */
Value bind_required(const Json* value, std::size_t parameter) {
    if (value == nullptr) {
        throw js::ThrownError("TypeError",
                              "Provided value cannot be bound to SQLite parameter " + std::to_string(parameter) + ".");
    }
    return bind_json(value, parameter);
}

std::string blob_id(const Json& id) { return js::to_string(&id); }

Json migrate_to_global_numbering(Json state) {
    Json& pull_requests = state["pullRequests"];
    std::vector<std::size_t> order(pull_requests.size());
    for (std::size_t i = 0; i < order.size(); ++i) order[i] = i;
    std::stable_sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) {
        const Json& left = pull_requests[a];
        const Json& right = pull_requests[b];
        int c = locale_compare(js::get_strict(&left, "createdAt", "left.createdAt"), js::get(&right, "createdAt"));
        if (c == 0) c = locale_compare(js::get_strict(&left, "id", "left.id"), js::get(&right, "id"));
        return c < 0;
    });
    for (std::size_t rank = 0; rank < order.size(); ++rank) {
        Json& record = pull_requests[order[rank]];
        if (record.is_object()) record["number"] = static_cast<std::int64_t>(rank + 1);
    }
    Json out = js::spread_copy(state);
    out["version"] = 2;
    out["nextPullRequestNumber"] = static_cast<std::int64_t>(order.size() + 1);
    return out;
}

Json validate_legacy_state(const Json& value) {
    const Json* version = js::get(&value, "version");
    const bool v1 = js::is_number(version) && js::to_number(version) == 1;
    const bool v2 = js::is_number(version) && js::to_number(version) == 2;
    if (!js::truthy(&value) || (!v1 && !v2) || !js::is_array(js::get(&value, "repositories"))
        || !js::is_array(js::get(&value, "pullRequests"))) {
        throw js::ThrownError("Error", "invalid schema");
    }
    if (v1) return migrate_to_global_numbering(value);
    const Json* next = js::get(&value, "nextPullRequestNumber");
    const double n = js::is_number(next) ? js::to_number(next) : 0;
    if (!js::is_number(next) || std::floor(n) != n || !std::isfinite(n) || n < 1) {
        throw js::ThrownError("Error", "invalid schema");
    }
    return value;
}

Json parse_pull_request_record(std::string_view text) {
    const Json parsed = js::parse_json(text);
    const Json* verification = js::get_strict(&parsed, "externalVerification", "pullRequest.externalVerification");
    Json out = js::spread_copy(parsed);
    out["externalVerification"] = js::nullish(verification) ? Json(nullptr) : *verification;
    return out;
}

void save_repository_row(Executor& tx, const Json& record) {
    tx.exec("INSERT INTO repositories (id, record) VALUES (?, ?) ON CONFLICT(id) DO UPDATE SET record = excluded.record",
            {bind_required(js::get_strict(&record, "id", "record.id"), 1), lapilli::json::stringify(record)});
}

void save_pull_request_row(Executor& tx, const Json* id, const Json& record) {
    tx.exec("INSERT INTO pull_requests (id, record) VALUES (?, ?) ON CONFLICT(id) DO UPDATE SET record = excluded.record",
            {bind_required(id, 1), lapilli::json::stringify(record)});
}

bool qa_eligible(const Json* check_status) {
    return js::equals(check_status, "queued") || js::equals(check_status, "running") || js::equals(check_status, "test_ok");
}

std::string normalize_root(const Json* path) {
    std::string text = js::to_string(path);
    std::replace(text.begin(), text.end(), '\\', '/');
    while (!text.empty() && text.back() == '/') text.pop_back();
    return js::to_lower_case(text);
}

} // namespace

std::string resolve_state_path(const cli::Env& env) {
    if (auto value = env.get(std::string(kStatePathEnv))) return *value;
    return node_path::join({node_path::dirname(cli::config::resolve_config_path(env)), std::string(kLegacyStateFile)});
}

std::string redirect_legacy_store_path(const std::string& path) {
    std::string base = path;
    while (base.size() > 1 && (base.back() == '/' || base.back() == '\\')) base.pop_back();
    const auto slash = base.find_last_of("/\\");
    const std::string last = slash == std::string::npos ? base : base.substr(slash + 1);
    return last == kLegacyStateFile ? node_path::join({node_path::dirname(path), "revisor.db"}) : path;
}

const Json* find_repository_by_root(const Json& repositories, const Json* root_path) {
    const std::string normalized = normalize_root(root_path);
    if (!repositories.is_array()) return nullptr;
    for (const Json& candidate : repositories) {
        const Json* root = js::get(&candidate, "rootPath");
        if (js::is_string(root) && normalize_root(root) == normalized) return &candidate;
    }
    return nullptr;
}

LocalPrStore::LocalPrStore(const cli::Env& env, LocalPrStoreOptions options)
    : path_(options.path ? *options.path : resolve_state_anchor_path(env)),
      target_(options.database ? *options.database : resolve_db_target(env)),
      now_(options.now ? std::move(options.now) : NowFn([] { return wallclock_iso(); })),
      create_id_(options.create_id ? std::move(options.create_id) : IdFn([] { return cli::new_random_uuid(); })),
      on_event_(options.on_event ? std::move(options.on_event) : EventFn([](const Json&) {})) {
    if (options.legacy_path) legacy_path_ = *options.legacy_path;
    else if (auto value = env.get(std::string(kStatePathEnv))) legacy_path_ = *value;
    else legacy_path_ = node_path::join({node_path::dirname(path_), std::string(kLegacyStateFile)});
}

LocalPrStore::~LocalPrStore() {
    try {
        close();
    } catch (...) {
    }
}

void LocalPrStore::ready() { database(); }

void LocalPrStore::close() {
    if (db_) {
        auto db = std::move(db_);
        db->close();
    }
}

Db& LocalPrStore::database() {
    if (!db_) db_ = open();
    return *db_;
}

std::unique_ptr<Db> LocalPrStore::open() {
    std::unique_ptr<Db> db;
    try {
        auto displaced = displace_legacy_json(path_);
        db = open_revisor_db(path_, target_);
        ensure_pr_list_revision(*db);
        import_legacy(*db, std::move(displaced));
        if (needs_anatomia_split(*db)) db->transaction([](Tx& tx) { return split_inline_anatomia(tx); });
        if (needs_review_report_split(*db)) split_inline_review_reports(*db);
        return db;
    } catch (const std::exception& error) {
        if (db) {
            try {
                db->close();
            } catch (...) {
            }
        }
        if (is_boundary_error(error)) throw;
        revisor_error("Revisor state is unreadable: " + path_);
    }
}

void LocalPrStore::import_legacy(Db& db, std::optional<Json> displaced) {
    bool rename_aside = false;
    const bool imported = db.transaction([&](Tx& tx) {
        auto done = get_meta(tx, kStateImportedKey);
        if (done && !done->empty()) return false;
        std::optional<Json> legacy = std::move(displaced);
        if ((!legacy || !js::truthy(&*legacy)) && legacy_path_ != path_ && cli::exists(legacy_path_)) {
            legacy = js::parse_json(cli::read_text_file(legacy_path_));
            rename_aside = true;
        }
        if (legacy && js::truthy(&*legacy)) {
            const Json state = validate_legacy_state(*legacy);
            for (const Json& record : state.at("repositories")) save_repository_row(tx, record);
            for (const Json& record : state.at("pullRequests")) {
                save_pull_request_row(tx, js::get_strict(&record, "id", "record.id"), record);
            }
            set_meta(tx, kNextPrNumberKey, js::to_string(js::get(&state, "nextPullRequestNumber")));
        }
        set_meta(tx, kStateImportedKey, "1");
        return true;
    });
    if (imported && rename_aside) {
        try {
            archive_legacy_json(legacy_path_);
        } catch (...) {
        }
    }
}

std::vector<Json> LocalPrStore::all_repositories(Executor& db) {
    std::vector<Json> out;
    for (const Row& row : db.query("SELECT record FROM repositories")) out.push_back(parse_repository_record(row.text("record")));
    return out;
}

std::optional<Json> LocalPrStore::find_repository_record(Executor& db, const Json* repository) {
    const std::string key = js::to_lower_case(js::to_string(repository));
    for (Json& candidate : all_repositories(db)) {
        if (lower(js::get_strict(&candidate, "repository", "candidate.repository")) == key) return std::move(candidate);
    }
    return std::nullopt;
}

namespace {

struct Heavy {
    Json light;
    std::optional<Json> anatomia;
    bool inline_ = false;
    std::optional<Json> review_report;
    bool report_inline = false;
};

Heavy detach_heavy(const Json& record) {
    Detached anatomia = detach_anatomia(record);
    Detached report = detach_review_report(anatomia.light);
    return {std::move(report.light), std::move(anatomia.value), anatomia.inline_, std::move(report.value), report.inline_};
}

} // namespace

std::vector<Json> LocalPrStore::all_pull_requests(Executor& db) {
    std::vector<Json> out;
    for (const Row& row : db.query("SELECT record FROM pull_requests")) {
        out.push_back(detach_heavy(parse_pull_request_record(row.text("record"))).light);
    }
    return out;
}

std::optional<LocalPrStore::Loaded> LocalPrStore::load_pull_request(Executor& db, const Json& id) {
    auto row = query_one(db, "SELECT record FROM pull_requests WHERE id = ?", {bind_json(&id, 1)});
    if (!row) return std::nullopt;
    Heavy heavy = detach_heavy(parse_pull_request_record(row->text("record")));
    return Loaded{std::move(heavy.light), std::move(heavy.anatomia), heavy.inline_, std::move(heavy.review_report),
                  heavy.report_inline};
}

Json LocalPrStore::attach_heavy(const Loaded& loaded, Executor& db, const Json& id) {
    const std::optional<Json> anatomia = loaded.inline_ ? loaded.anatomia : read_anatomia(db, blob_id(id));
    const std::optional<Json> report = loaded.report_inline ? loaded.review_report : read_review_report(db, blob_id(id));
    Json record = attach_review_report(loaded.light, report);
    if (anatomia) record["anatomia"] = *anatomia;
    return record;
}

std::optional<Json> LocalPrStore::get_pull_request_record(Executor& db, const Json& id) {
    auto loaded = load_pull_request(db, id);
    if (!loaded) return std::nullopt;
    return attach_heavy(*loaded, db, id);
}

void LocalPrStore::save_pull_request(Executor& tx, const Json& record, bool anatomia_touched,
                                     bool review_report_touched) {
    Heavy heavy = detach_heavy(record);
    const Json* id = js::get(&record, "id");
    save_pull_request_row(tx, id, heavy.light);
    const Json* job = js::get(&record, "jobId");
    const Json attempt = js::nullish(job) ? Json(nullptr) : *job;
    const std::string at = now_();
    if (anatomia_touched) write_anatomia(tx, blob_id(*id), heavy.anatomia, attempt, at);
    if (review_report_touched) write_review_report(tx, blob_id(*id), heavy.review_report, attempt, at);
}

std::map<std::string, Json> LocalPrStore::read_review_reports(const std::vector<std::string>& ids) {
    Db& db = database();
    std::map<std::string, Json> reports;
    for (const std::string& id : ids) {
        if (auto report = read_review_report(db, id)) reports.emplace(id, std::move(*report));
    }
    return reports;
}

void LocalPrStore::emit_pull_request(const char* type, const Json& record) {
    try {
        Json event = Json::object();
        event["type"] = type;
        assign(event, "pullRequestId", js::get(&record, "id"));
        assign(event, "repository", js::get(&record, "repository"));
        assign(event, "number", js::get(&record, "number"));
        assign(event, "status", js::get(&record, "status"));
        assign(event, "checkStatus", js::get(&record, "checkStatus"));
        assign(event, "updatedAt", js::get(&record, "updatedAt"));
        on_event_(event);
    } catch (...) {
        // Persistence succeeded already; an observer is never allowed to undo it.
    }
}

Json LocalPrStore::register_repository(const Json& repository) {
    return mutate([&](Tx& tx) {
        const std::string timestamp = now_();
        auto existing = find_repository_record(tx, js::get_strict(&repository, "repository", "repository.repository"));
        if (existing) {
            Json merged = js::spread_copy(*existing);
            js::spread_into(merged, repository);
            assign(merged, "id", js::get(&*existing, "id"));
            assign(merged, "createdAt", js::get(&*existing, "createdAt"));
            merged["updatedAt"] = timestamp;
            save_repository_row(tx, merged);
            return merged;
        }
        Json record = Json::object();
        record["id"] = create_id_();
        record["augurBlockTimeoutMs"] = js::number(logic::kDefaultAugurBlockTimeoutMs);
        js::spread_into(record, repository);
        record["pushGuard"] = nullptr;
        record["createdAt"] = timestamp;
        record["updatedAt"] = timestamp;
        save_repository_row(tx, record);
        return record;
    });
}

Json LocalPrStore::update_repository_workflow(const Json& repository, const Json& workflow) {
    return mutate([&](Tx& tx) -> Json {
        auto existing = find_repository_record(tx, &repository);
        if (!existing) return nullptr;
        (*existing)["workflow"] = workflow;
        (*existing)["updatedAt"] = now_();
        save_repository_row(tx, *existing);
        return *existing;
    });
}

Json LocalPrStore::update_repository_notify(const Json& repository, const Json& notify) {
    return mutate([&](Tx& tx) -> Json {
        auto existing = find_repository_record(tx, &repository);
        if (!existing) return nullptr;
        (*existing)["notify"] = notify;
        (*existing)["updatedAt"] = now_();
        save_repository_row(tx, *existing);
        return *existing;
    });
}

Json LocalPrStore::get_repository(const Json& repository) {
    auto found = find_repository_record(database(), &repository);
    return found ? *found : Json(nullptr);
}

Json LocalPrStore::find_repository_by_path(const Json& root_path) {
    Json repositories = Json::array();
    for (Json& record : all_repositories(database())) repositories.push_back(std::move(record));
    const Json* found = find_repository_by_root(repositories, &root_path);
    return found ? *found : Json(nullptr);
}

Json LocalPrStore::list_repositories() {
    std::vector<Json> repositories = all_repositories(database());
    std::stable_sort(repositories.begin(), repositories.end(), [](const Json& left, const Json& right) {
        return locale_compare(js::get(&left, "repository"), js::get(&right, "repository")) < 0;
    });
    Json out = Json::array();
    for (Json& record : repositories) out.push_back(std::move(record));
    return out;
}

Json LocalPrStore::create_pull_request(const Json& pull_request) {
    return persist_pull_request(pull_request, false).pull_request;
}

PersistOutcome LocalPrStore::create_pull_request_if_absent(const Json& pull_request) {
    return persist_pull_request(pull_request, true);
}

namespace {

/** candidate.status === status && candidate.repository.toLowerCase() === repository.toLowerCase() && heads match. */
bool same_head(const Json& candidate, const char* status, const Json* repository, const Json* head_sha) {
    if (!js::equals(js::get(&candidate, "status"), status)) return false;
    if (lower(js::get(&candidate, "repository")) != lower(repository)) return false;
    return lower(js::get(&candidate, "headSha")) == lower(head_sha);
}

} // namespace

PersistOutcome LocalPrStore::persist_pull_request(const Json& pull_request, bool deduplicate) {
    PersistOutcome outcome = mutate([&](Tx& tx) {
        if (deduplicate) {
            for (const Json& candidate : all_pull_requests(tx)) {
                if (same_head(candidate, "open", js::get_strict(&pull_request, "repository", "pullRequest.repository"),
                              js::get(&pull_request, "headSha"))) {
                    auto record = get_pull_request_record(tx, *js::get(&candidate, "id"));
                    return PersistOutcome{record ? *record : Json(nullptr), false};
                }
            }
        }
        const std::string timestamp = now_();
        const double number = take_counter(tx, kNextPrNumberKey);
        Json record = Json::object();
        record["id"] = create_id_();
        record["number"] = js::number(number);
        js::spread_into(record, pull_request);
        record["status"] = "open";
        record["checkStatus"] = "queued";
        record["mergeCommitSha"] = nullptr;
        record["mergeError"] = nullptr;
        record["lifecycleEvents"] = Json::array();
        record["releaseTag"] = nullptr;
        record["releaseUrl"] = nullptr;
        record["publication"] = nullptr;
        record["deferredPublishReason"] = nullptr;
        record["publishedAt"] = nullptr;
        record["externalVerification"] = nullptr;
        record["createdAt"] = timestamp;
        record["updatedAt"] = timestamp;
        save_pull_request(tx, record);
        return PersistOutcome{record, true};
    });
    if (outcome.created) emit_pull_request("pull_request.created", outcome.pull_request);
    return outcome;
}

Json LocalPrStore::get_pull_request(const Json& id) {
    auto record = get_pull_request_record(database(), id);
    return record ? *record : Json(nullptr);
}

Json LocalPrStore::get_pull_request_anatomia(const Json& id) {
    Db& db = database();
    auto loaded = load_pull_request(db, id);
    if (!loaded) return nullptr;
    const std::optional<Json> anatomia = loaded->inline_ ? loaded->anatomia : read_anatomia(db, blob_id(id));
    return anatomia ? *anatomia : Json(nullptr);
}

Json LocalPrStore::find_by_head(const char* status, const Json& repository, const Json& head_sha) {
    Db& db = database();
    for (const Json& candidate : all_pull_requests(db)) {
        if (same_head(candidate, status, &repository, &head_sha)) {
            auto record = get_pull_request_record(db, *js::get(&candidate, "id"));
            return record ? *record : Json(nullptr);
        }
    }
    return nullptr;
}

Json LocalPrStore::find_merged_pull_request_by_head(const Json& repository, const Json& head_sha) {
    return find_by_head("merged", repository, head_sha);
}

Json LocalPrStore::find_exact_pull_request(const Json& repository, const Json& head_sha) {
    return find_by_head("open", repository, head_sha);
}

Json LocalPrStore::list_pull_requests() {
    std::vector<Json> records = all_pull_requests(database());
    std::stable_sort(records.begin(), records.end(), [](const Json& left, const Json& right) {
        return locale_compare(js::get(&right, "createdAt"), js::get(&left, "createdAt")) < 0;
    });
    Json out = Json::array();
    for (Json& record : records) out.push_back(std::move(record));
    return out;
}

Json LocalPrStore::list_version() {
    auto revision = read_pr_list_revision(database());
    return revision ? Json(*revision) : Json(nullptr);
}

Json LocalPrStore::update_pull_request(const Json& id, const std::optional<Json>& patch) {
    return update_pull_request_with(id, [&](Json) { return patch; });
}

Json LocalPrStore::update_pull_request_with(const Json& id, const PatchFn& create_patch) {
    struct Outcome {
        Json pull_request;
        bool updated = false;
    };
    Outcome outcome = mutate([&](Tx& tx) {
        auto loaded = load_pull_request(tx, id);
        if (!loaded) revisor_error("Local PR '" + js::to_string(&id) + "' was not found.");
        Json record = attach_heavy(*loaded, tx, id);
        const std::optional<Json> patch = create_patch(record);
        if (!patch || !js::truthy(&*patch) || js::spread_copy(*patch).empty()) return Outcome{record, false};
        Json merged = record;
        js::spread_into(merged, *patch);
        assign(merged, "id", js::get(&record, "id"));
        merged["updatedAt"] = now_();
        save_pull_request(tx, merged, loaded->inline_ || js::has_own(*patch, "anatomia"),
                          loaded->report_inline || js::has_own(*patch, "reviewReport"));
        return Outcome{merged, true};
    });
    if (outcome.updated) emit_pull_request("pull_request.updated", outcome.pull_request);
    return outcome.pull_request;
}

Json LocalPrStore::append_pull_request_event(const Json& id, const Json& event) {
    Json updated = mutate([&](Tx& tx) {
        auto loaded = load_pull_request(tx, id);
        if (!loaded) revisor_error("Local PR '" + js::to_string(&id) + "' was not found.");
        const bool legacy_inline = loaded->inline_ || loaded->report_inline;
        Json record = legacy_inline ? attach_heavy(*loaded, tx, id) : loaded->light;
        const Json* existing = js::get(&record, "lifecycleEvents");
        Json events = js::is_array(existing) ? *existing : Json::array();
        Json entry = Json::object();
        entry["event"] = js::to_string(js::get_strict(&event, "event", "event.event"));
        entry["message"] = js::to_string(js::get(&event, "message"));
        const Json idle = "idle";
        entry["tone"] = js::to_string(js::coalesce(js::get(&event, "tone"), &idle));
        entry["at"] = now_();
        events.push_back(std::move(entry));
        if (events.size() > kMaxPullRequestEvents) {
            events.erase(events.begin(), events.begin() + static_cast<std::ptrdiff_t>(events.size() - kMaxPullRequestEvents));
        }
        record["lifecycleEvents"] = std::move(events);
        record["updatedAt"] = now_();
        if (!legacy_inline) {
            save_pull_request_row(tx, &id, record);
            return attach_review_report(record, std::nullopt);
        }
        save_pull_request(tx, record, loaded->inline_, loaded->report_inline);
        return record;
    });
    emit_pull_request("pull_request.updated", updated);
    return updated;
}

Json LocalPrStore::update_push_guard(const Json& repository, const Json& push_guard) {
    return mutate([&](Tx& tx) {
        auto record = find_repository_record(tx, &repository);
        if (!record) revisor_error("Repository '" + js::to_string(&repository) + "' is not registered.");
        (*record)["pushGuard"] = push_guard;
        (*record)["updatedAt"] = now_();
        save_repository_row(tx, *record);
        return *record;
    });
}

Json LocalPrStore::test_workflow_products() {
    struct Snapshot {
        std::vector<Json> repositories;
        std::vector<Json> pull_requests;
    };
    const Snapshot snapshot = database().transaction(
        [&](Tx& tx) {
            Snapshot out;
            out.repositories = all_repositories(tx);
            out.pull_requests = all_pull_requests(tx);
            return out;
        },
        TransactionMode::read);
    Json products = Json::array();
    for (const Json& repository : snapshot.repositories) {
        std::vector<const Json*> matching;
        for (const Json& pull_request : snapshot.pull_requests) {
            if (lower(js::get(&pull_request, "repository")) != lower(js::get(&repository, "repository"))) continue;
            if (!js::equals(js::get(&pull_request, "status"), "open")) continue;
            if (!qa_eligible(js::get(&pull_request, "checkStatus"))) continue;
            matching.push_back(&pull_request);
        }
        std::stable_sort(matching.begin(), matching.end(), [](const Json* left, const Json* right) {
            return locale_compare(js::get(right, "updatedAt"), js::get(left, "updatedAt")) < 0;
        });
        if (matching.empty()) continue;
        const Json& latest = *matching.front();
        const bool approved = js::equals(js::get(&latest, "checkStatus"), "test_ok");
        Json product = Json::object();
        assign(product, "repository", js::get(&repository, "repository"));
        assign(product, "pullRequestId", js::get(&latest, "id"));
        assign(product, "number", js::get(&latest, "number"));
        assign(product, "title", js::get(&latest, "title"));
        product["status"] = approved ? "Open / Test OK" : "Open / In Review";
        assign(product, "checkStatus", js::get(&latest, "checkStatus"));
        product["qaMode"] = approved ? "approved" : "early";
        assign(product, "headSha", js::get(&latest, "headSha"));
        const Json* reviewed = js::get(&latest, "reviewedHeadSha");
        product["reviewedHeadSha"] = approved && !js::nullish(reviewed) ? *reviewed : Json(nullptr);
        const Json* verification = js::get(&latest, "externalVerification");
        product["externalVerification"] = js::nullish(verification) ? Json(nullptr) : *verification;
        assign(product, "updatedAt", js::get(&latest, "updatedAt"));
        products.push_back(std::move(product));
    }
    return products;
}

} // namespace revisor::store
