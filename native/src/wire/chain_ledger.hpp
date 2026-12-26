// Domain: service-link
// The chains that other services started here, kept over a restart in the table `service_chains` of the state DB. One
// process at a time has the ledger of a DB.
#pragma once

#include "store/db_port.hpp"
#include "store/exclusive_file.hpp"
#include "store/revisor_db.hpp"

#include <portus/chain_host.hpp>

#include <memory>
#include <string>
#include <vector>

namespace revisor::wire {

/** Thread-safety: not thread-safe. */
class ChainLedger {
public:
    /** Throws std::runtime_error when another process has the ledger. */
    explicit ChainLedger(const std::string& state_path, const store::DbTarget& target = {});

    void save(const portus::ChainRecord& record);
    void forget(const portus::ChainKey& key);
    /** Deletes the rows that cannot be read. */
    std::vector<portus::ChainRecord> load();

private:
    std::unique_ptr<store::ExclusiveFile> owner_;
    std::unique_ptr<store::Db> db_;
};

} // namespace revisor::wire
