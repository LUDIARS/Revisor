// Domain: persistent-review-state
// LocalPrStore: the repositories and local pull requests in the state DB (src/state-store.mjs).
#pragma once

#include "cli/context.hpp"
#include "store/blobs.hpp"
#include "store/revisor_db.hpp"

#include "lapilli/json.hpp"

#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace revisor::store {

using lapilli::Json;

inline constexpr std::string_view kStateImportedKey = "state_imported";
inline constexpr std::string_view kNextPrNumberKey = "nextPullRequestNumber";

/** resolveStatePath: REVISOR_STATE_PATH, or revisor.state.json beside the config file. */
std::string resolve_state_path(const cli::Env& env);
/** redirectLegacyStorePath: a path ending in revisor.state.json reads as the revisor.db beside it. */
std::string redirect_legacy_store_path(const std::string& path);
/** findRepositoryByRoot (src/repository-path.mjs): nullptr when no record has that checkout. */
const Json* find_repository_by_root(const Json& repositories, const Json* root_path);

using NowFn = std::function<std::string()>;
using IdFn = std::function<std::string()>;
using EventFn = std::function<void(const Json&)>;

struct LocalPrStoreOptions {
    std::optional<std::string> path;        // default: resolve_state_anchor_path(env)
    std::optional<DbTarget> database;       // default: resolve_db_target(env)
    std::optional<std::string> legacy_path; // default: REVISOR_STATE_PATH or revisor.state.json beside path
    NowFn now;                              // default: the wall clock
    IdFn create_id;                         // default: crypto.randomUUID
    EventFn on_event;                       // default: nothing
};

struct PersistOutcome {
    Json pull_request;
    bool created = false;
};

/** A patch computed from a copy of the current record; nullopt is `undefined`. */
using PatchFn = std::function<std::optional<Json>(Json)>;

class LocalPrStore {
public:
    explicit LocalPrStore(const cli::Env& env, LocalPrStoreOptions options = {});
    ~LocalPrStore();
    LocalPrStore(const LocalPrStore&) = delete;
    LocalPrStore& operator=(const LocalPrStore&) = delete;

    [[nodiscard]] const std::string& path() const noexcept { return path_; }
    [[nodiscard]] const std::string& legacy_path() const noexcept { return legacy_path_; }

    void ready();
    void close();
    /** The open port (opens it). */
    Db& database();

    std::map<std::string, Json> read_review_reports(const std::vector<std::string>& ids);
    void emit_pull_request(const char* type, const Json& record);

    Json register_repository(const Json& repository);
    Json update_repository_workflow(const Json& repository, const Json& workflow);
    Json update_repository_notify(const Json& repository, const Json& notify);
    Json get_repository(const Json& repository);
    Json find_repository_by_path(const Json& root_path);
    Json list_repositories();

    Json create_pull_request(const Json& pull_request);
    PersistOutcome create_pull_request_if_absent(const Json& pull_request);
    Json get_pull_request(const Json& id);
    Json get_pull_request_anatomia(const Json& id);
    Json find_merged_pull_request_by_head(const Json& repository, const Json& head_sha);
    Json find_exact_pull_request(const Json& repository, const Json& head_sha);
    Json list_pull_requests();
    /** "pr-list-v1:<n>" or null. */
    Json list_version();
    Json update_pull_request(const Json& id, const std::optional<Json>& patch);
    Json update_pull_request_with(const Json& id, const PatchFn& create_patch);
    Json append_pull_request_event(const Json& id, const Json& event);
    Json update_push_guard(const Json& repository, const Json& push_guard);
    Json test_workflow_products();

private:
    struct Loaded {
        Json light;
        std::optional<Json> anatomia;
        bool inline_ = false;
        std::optional<Json> review_report;
        bool report_inline = false;
    };

    std::unique_ptr<Db> open();
    void import_legacy(Db& db, std::optional<Json> displaced);
    template <typename Run>
    auto mutate(Run&& run) {
        return database().transaction([&](Tx& tx) { return run(tx); });
    }
    std::vector<Json> all_repositories(Executor& db);
    std::optional<Json> find_repository_record(Executor& db, const Json* repository);
    std::vector<Json> all_pull_requests(Executor& db);
    std::optional<Loaded> load_pull_request(Executor& db, const Json& id);
    Json attach_heavy(const Loaded& loaded, Executor& db, const Json& id);
    std::optional<Json> get_pull_request_record(Executor& db, const Json& id);
    void save_pull_request(Executor& tx, const Json& record, bool anatomia_touched = true,
                           bool review_report_touched = true);
    PersistOutcome persist_pull_request(const Json& pull_request, bool deduplicate);
    Json find_by_head(const char* status, const Json& repository, const Json& head_sha);

    std::string path_;
    DbTarget target_;
    std::string legacy_path_;
    NowFn now_;
    IdFn create_id_;
    EventFn on_event_;
    std::unique_ptr<Db> db_;
};

} // namespace revisor::store
