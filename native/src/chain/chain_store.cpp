// Domain: review-chain
#include "chain/chain_store.hpp"

#include <exception>
#include <utility>

namespace revisor::chain {

namespace {

constexpr const char* kSchema =
    "CREATE TABLE IF NOT EXISTS review_chains (\n"
    "  service TEXT NOT NULL,\n"
    "  chain TEXT NOT NULL,\n"
    "  call TEXT NOT NULL,\n"
    "  job_id TEXT NOT NULL,\n"
    "  digest TEXT NOT NULL,\n"
    "  context TEXT NOT NULL,\n"
    "  accepted_at INTEGER NOT NULL,\n"
    "  record TEXT,\n"
    "  PRIMARY KEY (service, chain, call)\n"
    ")";

store::Params key_values(const portus::ChainKey& key) { return {key.service, key.chain, key.call}; }

std::optional<StoredChain> read(const store::Row& row) {
    try {
        StoredChain out;
        out.key = {row.text("service"), row.text("chain"), row.text("call")};
        out.job_id = row.text("job_id");
        out.digest = row.text("digest");
        out.accepted_at = row.integer("accepted_at");
        auto context = portus::parse_chain_context(portus::Json::parse(row.text("context")));
        if (!context.value) return std::nullopt;
        out.context = std::move(*context.value);
        if (row.is_null("record")) return out;
        auto record = portus::parse_chain_record(portus::Json::parse(row.text("record")));
        if (!record.value) return std::nullopt;
        out.record = std::move(*record.value);
        return out;
    } catch (const portus::JsonError&) {
        return std::nullopt;
    }
}

} // namespace

ChainStore::ChainStore(const std::string& state_path, const store::DbTarget& target)
    : db_(store::open_revisor_db(state_path, target)) {
    db_->exec(kSchema);
}

void ChainStore::add(const StoredChain& chain) {
    store::Params values = key_values(chain.key);
    values.insert(values.end(), {chain.job_id, chain.digest, portus::to_json(chain.context).dump(), chain.accepted_at});
    db_->exec("INSERT INTO review_chains (service, chain, call, job_id, digest, context, accepted_at) VALUES (?, ?, ?, ?, ?, ?, ?)", values);
}

void ChainStore::finish(const portus::ChainRecord& record) {
    store::Params values{portus::to_json(record).dump()};
    for (const store::Value& value : key_values(record.key)) values.push_back(value);
    db_->exec("UPDATE review_chains SET record = ? WHERE service = ? AND chain = ? AND call = ?", values);
}

void ChainStore::forget(const portus::ChainKey& key) {
    db_->exec("DELETE FROM review_chains WHERE service = ? AND chain = ? AND call = ?", key_values(key));
}

bool ChainStore::has_job(const std::string& job_id) {
    return !db_->query("SELECT 1 AS found FROM review_chains WHERE job_id = ? LIMIT 1", {job_id}).empty();
}

std::vector<StoredChain> ChainStore::load() {
    std::vector<StoredChain> out;
    for (const store::Row& row : db_->query("SELECT * FROM review_chains ORDER BY accepted_at, chain")) {
        if (auto chain = read(row)) out.push_back(std::move(*chain));
        else forget({row.text("service"), row.text("chain"), row.text("call")});
    }
    return out;
}

} // namespace revisor::chain
