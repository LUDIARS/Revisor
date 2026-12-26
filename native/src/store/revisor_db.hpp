// Domain: persistent-review-state
// The state DB entry points: src/revisor-db.mjs, src/db-target.mjs, src/db-access-boundary.mjs and
// src/pr-list-revision.mjs.
//
// Native opens the SQLite state DB only. REVISOR_DB_BACKEND=postgres and REVISOR_DB_DUAL_WRITE=1
// stop with an error (spec/plan/native-migration.md, stage 3).
#pragma once

#include "cli/context.hpp"
#include "store/db_port.hpp"

#include "lapilli/json.hpp"

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

namespace revisor::store {

using lapilli::Json;

// --- db-access-boundary.mjs ----------------------------------------------------------------------

enum class DbRole { server, worker, client };
/** declareProcessDbRole. */
void declare_process_db_role(DbRole role);
/** processDbRole (nullopt when nothing was declared). */
std::optional<DbRole> process_db_role();
/** resetProcessDbRole (tests). */
void reset_process_db_role();
/** assertDbAccessAllowed: throws ThrownError("DbBoundaryError") in a process declared as a client. */
void assert_db_access_allowed();
/** Whether an error thrown by the stores is the boundary refusal (passed through unwrapped). */
bool is_boundary_error(const std::exception& error);

// --- db-target.mjs -------------------------------------------------------------------------------

/** Which file the port opens: the anchor path, or `path` when a test pins a file. */
struct DbTarget {
    std::optional<std::string> path;
};

/** resolveDbTarget for native: SQLite only. Throws RevisorError for a bad or unsupported setting. */
DbTarget resolve_db_target(const cli::Env& env);

// --- revisor-db.mjs ------------------------------------------------------------------------------

/** resolveStateAnchorPath: REVISOR_DB_PATH, or revisor.db beside the config file. */
std::string resolve_state_anchor_path(const cli::Env& env);
/** parseRepositoryRecord: `{ augurBlockTimeoutMs: <default>, ...JSON.parse(record) }`. */
Json parse_repository_record(std::string_view record);
/** displaceLegacyJson: the parsed legacy JSON at `path` (archived), or nullopt. */
std::optional<Json> displace_legacy_json(const std::string& path);
/** archiveLegacyJson: moves `path` to `<path>.migrated` (`.migrated.N` when taken). Returns the archive path. */
std::string archive_legacy_json(const std::string& path);

/** openRevisorDb for SQLite. Checks the role boundary first. */
std::unique_ptr<Db> open_revisor_db(const std::string& path, const DbTarget& target = {}, bool read_only = false,
                                    const TransactionLimits& limits = {});

std::optional<std::string> get_meta(Executor& db, std::string_view key);
void set_meta(Executor& db, std::string_view key, std::string_view value);
/** takeCounter: the counter's current value (parseInt of meta, "1" when unset), stored + 1. */
double take_counter(Executor& tx, std::string_view key);

// --- pr-list-revision.mjs ------------------------------------------------------------------------

inline constexpr std::string_view kPrListRevisionSchemaKey = "pr_list_revision_schema";
inline constexpr std::string_view kPrListRevisionSchemaVersion = "2";
inline constexpr std::string_view kPrListRevisionKey = "pr_list_revision";

void ensure_pr_list_revision(Db& db);
/** "pr-list-v1:<n>", or nullopt when the revision is missing. */
std::optional<std::string> read_pr_list_revision(Executor& db);

// --- values --------------------------------------------------------------------------------------

/**
 * A JS value bound as node:sqlite binds it: a string as TEXT, a number as REAL, null (and a
 * missing value read through `?? null`) as NULL. Booleans, objects and arrays throw the TypeError
 * node:sqlite throws ("Provided value cannot be bound to SQLite parameter N.").
 */
Value bind_json(const Json* value, std::size_t parameter);
/** A column value as node:sqlite returns it (BLOB as {"$blob": "<hex>"} for the eval layer). */
Json value_to_json(const Value& value);
/** A row as an object in column order. */
Json row_to_json(const Row& row);
/** A column's TEXT (throws std::out_of_range when missing). */
std::string text_of(const Row& row, std::string_view column);

/** Number.parseInt(text, 10). NaN when no digits lead. */
double parse_int(std::string_view text);

} // namespace revisor::store
