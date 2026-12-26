// Domain: service-link
// The chains that other services started here, kept over a restart in the table `service_chains` of the state DB. One
// process at a time has the ledger of a DB.
#pragma once

#include "store/db_port.hpp"
#include "store/exclusive_file.hpp"
#include "store/revisor_db.hpp"

#include <portus/chain_host.hpp>

#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace revisor::wire {

/** Thread-safety: thread-safe. */
class ChainLedger {
public:
    /** Throws std::runtime_error when another process has the ledger. */
    explicit ChainLedger(const std::string& state_path, const store::DbTarget& target = {});

    void save(const portus::ChainRecord& record);
    void forget(const portus::ChainKey& key);
    /** The request that started a chain, for a server that goes on with it. Kept until the chain has ended. */
    void remember_request(const portus::ChainKey& key, const portus::Json& params);
    std::optional<portus::Json> request_of(const portus::ChainKey& key);
    /** The review a chain follows, for a server that goes on with it. */
    void remember_job(const portus::ChainKey& key, const std::string& job_id);
    std::optional<std::string> job_of(const portus::ChainKey& key);
    /** Deletes the rows that cannot be read. */
    std::vector<portus::ChainRecord> load();

private:
    /** Under the lock. */
    void forget_request(const portus::ChainKey& key);

    std::mutex mutex_;
    std::unique_ptr<store::ExclusiveFile> owner_;
    std::unique_ptr<store::Db> db_;
};

} // namespace revisor::wire
