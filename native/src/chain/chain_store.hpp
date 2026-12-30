// Domain: review-chain
// The chains this server has accepted, kept over a restart in the table `review_chains` of the state DB. While a review
// runs its row only says which job it is: the facts of the job (review_journal.hpp) hold the rest. When the chain is
// over the row holds the whole record.
#pragma once

#include "store/db_port.hpp"
#include "store/revisor_db.hpp"

#include <portus/chain_host.hpp>

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace revisor::chain {

struct StoredChain {
    portus::ChainKey key;
    std::string job_id;
    std::string digest;
    /** As the caller gave it, so that the chain can be accepted again. */
    portus::ChainContext context;
    /** Unix ms. */
    std::int64_t accepted_at = 0;
    /** Once the chain is over. */
    std::optional<portus::ChainRecord> record;
};

/** Thread-safety: not thread-safe. */
class ChainStore {
public:
    explicit ChainStore(const std::string& state_path, const store::DbTarget& target = {});

    void add(const StoredChain& chain);
    void finish(const portus::ChainRecord& record);
    void forget(const portus::ChainKey& key);
    /** Whether a chain of the job is or was here. */
    bool has_job(const std::string& job_id);
    /** Deletes the rows that cannot be read. */
    std::vector<StoredChain> load();

private:
    std::unique_ptr<store::Db> db_;
};

} // namespace revisor::chain
