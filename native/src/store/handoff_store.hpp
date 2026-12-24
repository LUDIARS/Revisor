// Domain: remote-publication
// The approved-push handoff ledger in the state DB (src/push-handoff-store.mjs).
#pragma once

#include "store/revisor_db.hpp"

#include "lapilli/json.hpp"

#include <memory>
#include <string>

namespace revisor::store {

using lapilli::Json;

/** ensurePushHandoffTable. */
void ensure_push_handoff_table(Executor& db);

class PushHandoffStore {
public:
    /** Opens the DB and the table; closes the port again when the table cannot be made. */
    static std::unique_ptr<PushHandoffStore> open(const std::string& path, const DbTarget& target = {});
    explicit PushHandoffStore(std::unique_ptr<Db> db) : db_(std::move(db)) {}

    void close();
    /** The row with `document` and `detail` parsed, or null. */
    Json find(const Json& id);
    /** false when the id is already in the ledger. */
    bool create(const Json& handoff, const Json& session_id, const Json& digest, const Json& now);
    /** Throws ThrownError("HandoffTransitionConflictError") unless exactly the row in `from` moved. */
    void transition(const Json& id, const Json& from, const Json& to, const Json& detail, const Json& now);
    Db& database() { return *db_; }

private:
    std::unique_ptr<Db> db_;
};

} // namespace revisor::store
