// Domain: persistent-review-state
#include "store/revisor_db.hpp"

#include "cli/config_store.hpp"
#include "common/js_json.hpp"
#include "common/js_value.hpp"
#include "common/node_path.hpp"
#include "logic/local_contracts.hpp"

#include "lapilli/fs.hpp"

#include <cctype>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <limits>

namespace revisor::store {

namespace {

std::optional<DbRole>& declared_role() {
    static std::optional<DbRole> role;
    return role;
}

constexpr std::string_view kBoundaryMessage =
    "この Revisor のプロセス (CLI / hook) は状態 DB を開けません。"
    "DB に触るのは Revisor サーバとサーバが起動したワーカーだけで、"
    "CLI と hook はサーバの loopback API を通します (spec/feature/db-access-boundary.md)。";

constexpr std::string_view kSqliteMagic = "SQLite format 3";

std::string lower_ascii(std::string text) {
    for (char& c : text)
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + 32);
    return text;
}

std::string trim_ascii(std::string_view text) {
    std::size_t start = 0;
    std::size_t end = text.size();
    while (start < end && std::isspace(static_cast<unsigned char>(text[start]))) ++start;
    while (end > start && std::isspace(static_cast<unsigned char>(text[end - 1]))) --end;
    return std::string(text.substr(start, end - start));
}

bool is_sqlite_file(const std::string& path) {
    std::ifstream in(lapilli::fs::from_utf8(path), std::ios::binary);
    char header[15] = {};
    in.read(header, sizeof header);
    return std::string_view(header, static_cast<std::size_t>(in.gcount())) == kSqliteMagic;
}

} // namespace

void declare_process_db_role(DbRole role) { declared_role() = role; }
std::optional<DbRole> process_db_role() { return declared_role(); }
void reset_process_db_role() { declared_role().reset(); }

void assert_db_access_allowed() {
    if (declared_role() != DbRole::client) return;
    throw js::ThrownError("DbBoundaryError", std::string(kBoundaryMessage));
}

bool is_boundary_error(const std::exception& error) {
    const auto* thrown = dynamic_cast<const js::ThrownError*>(&error);
    return thrown != nullptr && thrown->name() == "DbBoundaryError";
}

DbTarget resolve_db_target(const cli::Env& env) {
    const std::string configured = lower_ascii(trim_ascii(env.get("REVISOR_DB_BACKEND").value_or("")));
    const std::string backend = configured.empty() ? "sqlite" : configured;
    if (backend != "sqlite" && backend != "postgres") {
        throw js::ThrownError("RevisorError", "REVISOR_DB_BACKEND must be 'sqlite' or 'postgres'.");
    }
    const std::string dual = lower_ascii(trim_ascii(env.get("REVISOR_DB_DUAL_WRITE").value_or("")));
    bool dual_on = false;
    if (dual == "1" || dual == "true" || dual == "on" || dual == "yes") dual_on = true;
    else if (!(dual.empty() || dual == "0" || dual == "false" || dual == "off" || dual == "no")) {
        throw js::ThrownError("RevisorError", "REVISOR_DB_DUAL_WRITE must be '1' or '0'.");
    }
    if (backend == "postgres" || dual_on) {
        throw js::ThrownError("RevisorError",
                              "The native Revisor opens the SQLite state DB only; REVISOR_DB_BACKEND=postgres and "
                              "REVISOR_DB_DUAL_WRITE=1 are not supported in native.");
    }
    return {};
}

std::string resolve_state_anchor_path(const cli::Env& env) {
    if (auto path = env.get("REVISOR_DB_PATH")) return *path;
    return node_path::join({node_path::dirname(cli::config::resolve_config_path(env)), "revisor.db"});
}

Json parse_repository_record(std::string_view record) {
    Json out = Json::object();
    out["augurBlockTimeoutMs"] = js::number(logic::kDefaultAugurBlockTimeoutMs);
    js::spread_into(out, js::parse_json(record));
    return out;
}

std::optional<Json> displace_legacy_json(const std::string& path) {
    assert_db_access_allowed();
    if (!cli::exists(path)) return std::nullopt;
    if (is_sqlite_file(path)) return std::nullopt;
    std::string raw;
    try {
        raw = cli::read_text_file(path);
    } catch (const cli::CliError& error) {
        throw js::ThrownError("Error", error.what());
    }
    if (raw.empty()) return std::nullopt;
    if (raw.starts_with(kSqliteMagic)) return std::nullopt;
    Json value = js::parse_json(raw);
    archive_legacy_json(path);
    return value;
}

std::string archive_legacy_json(const std::string& path) {
    const auto source = lapilli::fs::from_utf8(path);
    for (int suffix = 0;; ++suffix) {
        const std::string archive = suffix == 0 ? path + ".migrated" : path + ".migrated." + std::to_string(suffix);
        std::error_code code;
        std::filesystem::copy_file(source, lapilli::fs::from_utf8(archive), std::filesystem::copy_options::none, code);
        if (code == std::errc::file_exists) continue;
        if (code) throw js::ThrownError("Error", code.message());
        std::filesystem::remove(source, code);
        if (code) throw js::ThrownError("Error", code.message());
        return archive;
    }
}

std::unique_ptr<Db> open_revisor_db(const std::string& path, const DbTarget& target, bool read_only,
                                    const TransactionLimits& limits) {
    assert_db_access_allowed();
    OpenOptions options;
    options.read_only = read_only;
    options.limits = limits;
    return Db::open(target.path.value_or(path), options);
}

std::optional<std::string> get_meta(Executor& db, std::string_view key) {
    auto row = query_one(db, "SELECT value FROM meta WHERE key = ?", {std::string(key)});
    if (!row) return std::nullopt;
    return row->text("value");
}

void set_meta(Executor& db, std::string_view key, std::string_view value) {
    db.exec("INSERT INTO meta (key, value) VALUES (?, ?) ON CONFLICT(key) DO UPDATE SET value = excluded.value",
            {std::string(key), std::string(value)});
}

double parse_int(std::string_view text) {
    std::size_t i = 0;
    while (i < text.size() && std::isspace(static_cast<unsigned char>(text[i]))) ++i;
    bool negative = false;
    if (i < text.size() && (text[i] == '+' || text[i] == '-')) negative = text[i++] == '-';
    double value = 0;
    std::size_t digits = 0;
    while (i < text.size() && text[i] >= '0' && text[i] <= '9') {
        value = value * 10 + (text[i++] - '0');
        ++digits;
    }
    if (digits == 0) return std::numeric_limits<double>::quiet_NaN();
    return negative ? -value : value;
}

double take_counter(Executor& tx, std::string_view key) {
    const double current = parse_int(get_meta(tx, key).value_or("1"));
    set_meta(tx, key, lapilli::json::number_to_js_string(current + 1));
    return current;
}

void ensure_pr_list_revision(Db& db) {
    if (get_meta(db, kPrListRevisionSchemaKey) == kPrListRevisionSchemaVersion) return;
    db.transaction([&](Tx& tx) {
        if (get_meta(tx, kPrListRevisionSchemaKey) == kPrListRevisionSchemaVersion) return;
        if (!get_meta(tx, kPrListRevisionKey)) set_meta(tx, kPrListRevisionKey, "0");
        for (const char* table :
             {"pull_requests", "pull_request_anatomia", "pull_request_review_reports", "pull_request_blobs", "repositories"}) {
            for (const char* operation : {"INSERT", "UPDATE", "DELETE"}) {
                std::string lower = lower_ascii(operation);
                tx.exec("\n          CREATE TRIGGER IF NOT EXISTS pr_list_revision_" + std::string(table) + "_" + lower
                        + "\n          AFTER " + operation + " ON " + table
                        + "\n          BEGIN\n            UPDATE meta SET value = CAST(value AS INTEGER) + 1 WHERE key = '"
                        + std::string(kPrListRevisionKey) + "';\n          END");
            }
        }
        set_meta(tx, kPrListRevisionSchemaKey, kPrListRevisionSchemaVersion);
    });
}

std::optional<std::string> read_pr_list_revision(Executor& db) {
    auto revision = get_meta(db, kPrListRevisionKey);
    if (!revision) return std::nullopt;
    return "pr-list-v1:" + *revision;
}

Value bind_json(const Json* value, std::size_t parameter) {
    if (value == nullptr || value->is_null()) return std::monostate{};
    if (value->is_string()) return value->get<std::string>();
    if (value->is_number()) return lapilli::json::js_number_value(*value);
    throw js::ThrownError("TypeError",
                          "Provided value cannot be bound to SQLite parameter " + std::to_string(parameter) + ".");
}

Json value_to_json(const Value& value) {
    if (std::holds_alternative<std::monostate>(value)) return nullptr;
    if (std::holds_alternative<std::int64_t>(value)) return js::number(static_cast<double>(std::get<std::int64_t>(value)));
    if (std::holds_alternative<double>(value)) return js::number(std::get<double>(value));
    if (std::holds_alternative<std::string>(value)) return std::get<std::string>(value);
    static constexpr char kHex[] = "0123456789abcdef";
    std::string hex;
    for (unsigned char c : std::get<Blob>(value).bytes) {
        hex.push_back(kHex[c >> 4]);
        hex.push_back(kHex[c & 15]);
    }
    Json out = Json::object();
    out["$blob"] = hex;
    return out;
}

Json row_to_json(const Row& row) {
    Json out = Json::object();
    for (const auto& [name, value] : row.columns()) out[name] = value_to_json(value);
    return out;
}

std::string text_of(const Row& row, std::string_view column) { return row.text(column); }

} // namespace revisor::store
