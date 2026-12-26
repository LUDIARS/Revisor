// Domain: remote-publication
#include "store/handoff_store.hpp"

#include "common/js_json.hpp"
#include "common/js_ops.hpp"
#include "common/js_value.hpp"

namespace revisor::store {

namespace {

constexpr const char* kTableSchema = "CREATE TABLE IF NOT EXISTS push_handoffs (\n"
                                     "  id TEXT PRIMARY KEY, digest TEXT NOT NULL, document TEXT NOT NULL,\n"
                                     "  session_id TEXT NOT NULL, status TEXT NOT NULL, detail TEXT NOT NULL,\n"
                                     "  updated_at TEXT NOT NULL)";

Value bind_required(const Json* value, std::size_t parameter) {
    if (value == nullptr) {
        throw js::ThrownError("TypeError",
                              "Provided value cannot be bound to SQLite parameter " + std::to_string(parameter) + ".");
    }
    return bind_json(value, parameter);
}

} // namespace

void ensure_push_handoff_table(Executor& db) { db.exec(kTableSchema); }

std::unique_ptr<PushHandoffStore> PushHandoffStore::open(const std::string& path, const DbTarget& target) {
    std::unique_ptr<Db> db = open_revisor_db(path, target);
    try {
        ensure_push_handoff_table(*db);
    } catch (...) {
        db->close();
        throw;
    }
    return std::make_unique<PushHandoffStore>(std::move(db));
}

void PushHandoffStore::close() {
    if (db_) db_->close();
}

Json PushHandoffStore::find(const Json& id) {
    auto row = query_one(*db_, "SELECT * FROM push_handoffs WHERE id=?", {bind_required(&id, 1)});
    if (!row) return nullptr;
    Json out = row_to_json(*row);
    out["document"] = js::parse_json(js::to_string(js::get(&out, "document")));
    out["detail"] = js::parse_json(js::to_string(js::get(&out, "detail")));
    return out;
}

bool PushHandoffStore::create(const Json& handoff, const Json& session_id, const Json& digest, const Json& now) {
    const ExecResult result = db_->exec(
        "INSERT INTO push_handoffs\n      (id,digest,document,session_id,status,detail,updated_at) "
        "VALUES(?,?,?,?,'awaiting_approval','{}',?)\n      ON CONFLICT(id) DO NOTHING",
        {bind_required(js::get_strict(&handoff, "id", "handoff.id"), 1), bind_required(&digest, 2),
         lapilli::json::stringify(handoff), bind_required(&session_id, 4), bind_required(&now, 5)});
    return result.changes == 1;
}

void PushHandoffStore::transition(const Json& id, const Json& from, const Json& to, const Json& detail, const Json& now) {
    const ExecResult result =
        db_->exec("UPDATE push_handoffs SET status=?,detail=?,updated_at=? WHERE id=? AND status=?",
                  {bind_required(&to, 1), lapilli::json::stringify(detail), bind_required(&now, 3), bind_required(&id, 4),
                   bind_required(&from, 5)});
    if (result.changes != 1) {
        throw js::ThrownError("HandoffTransitionConflictError", "Handoff ownership changed; refusing publication");
    }
}

} // namespace revisor::store
