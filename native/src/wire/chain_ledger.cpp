// Domain: service-link
#include "wire/chain_ledger.hpp"

#include "lapilli/fs.hpp"

#include <filesystem>
#include <optional>
#include <stdexcept>
#include <utility>

namespace revisor::wire {
namespace {

constexpr const char* kSchema =
    "CREATE TABLE IF NOT EXISTS service_chains (\n"
    "  service TEXT NOT NULL,\n"
    "  chain TEXT NOT NULL,\n"
    "  call TEXT NOT NULL,\n"
    "  record TEXT NOT NULL,\n"
    "  PRIMARY KEY (service, chain, call)\n"
    ")";

constexpr const char* kJobSchema =
    "CREATE TABLE IF NOT EXISTS service_chain_jobs (\n"
    "  service TEXT NOT NULL,\n"
    "  chain TEXT NOT NULL,\n"
    "  call TEXT NOT NULL,\n"
    "  job_id TEXT NOT NULL,\n"
    "  PRIMARY KEY (service, chain, call)\n"
    ")";

constexpr const char* kRequestSchema =
    "CREATE TABLE IF NOT EXISTS service_chain_requests (\n"
    "  service TEXT NOT NULL,\n"
    "  chain TEXT NOT NULL,\n"
    "  call TEXT NOT NULL,\n"
    "  params TEXT NOT NULL,\n"
    "  PRIMARY KEY (service, chain, call)\n"
    ")";

/** The file whose holder has the ledger of the DB, however the path of the DB was written. */
std::string owner_path(const std::string& state_path, const store::DbTarget& target) {
    return lapilli::fs::to_utf8(std::filesystem::weakly_canonical(lapilli::fs::from_utf8(target.path.value_or(state_path)))) + ".service-chains";
}

std::optional<portus::ChainRecord> read(const std::string& text) {
    try {
        return portus::parse_chain_record(portus::Json::parse(text)).value;
    } catch (const portus::JsonError&) {
        return std::nullopt;
    }
}

} // namespace

ChainLedger::ChainLedger(const std::string& state_path, const store::DbTarget& target)
    : owner_(store::ExclusiveFile::try_hold(owner_path(state_path, target))) {
    if (!owner_) throw std::runtime_error("another server has the service chains of this DB");
    db_ = store::open_revisor_db(state_path, target);
    db_->exec(kSchema);
    db_->exec(kJobSchema);
    db_->exec(kRequestSchema);
}

void ChainLedger::save(const portus::ChainRecord& record) {
    const std::lock_guard lock(mutex_);
    db_->exec("INSERT INTO service_chains (service, chain, call, record) VALUES (?, ?, ?, ?)\n"
              "ON CONFLICT (service, chain, call) DO UPDATE SET record = excluded.record",
              {record.key.service, record.key.chain, record.key.call, portus::to_json(record).dump()});
    if (record.finished_at_ms) forget_request(record.key);
}

void ChainLedger::forget(const portus::ChainKey& key) {
    const std::lock_guard lock(mutex_);
    db_->exec("DELETE FROM service_chains WHERE service = ? AND chain = ? AND call = ?", {key.service, key.chain, key.call});
    db_->exec("DELETE FROM service_chain_jobs WHERE service = ? AND chain = ? AND call = ?", {key.service, key.chain, key.call});
    forget_request(key);
}

void ChainLedger::forget_request(const portus::ChainKey& key) {
    db_->exec("DELETE FROM service_chain_requests WHERE service = ? AND chain = ? AND call = ?", {key.service, key.chain, key.call});
}

void ChainLedger::remember_request(const portus::ChainKey& key, const portus::Json& params) {
    const std::lock_guard lock(mutex_);
    db_->exec("INSERT OR REPLACE INTO service_chain_requests (service, chain, call, params) VALUES (?, ?, ?, ?)",
              {key.service, key.chain, key.call, params.dump()});
}

std::optional<portus::Json> ChainLedger::request_of(const portus::ChainKey& key) {
    std::unique_lock lock(mutex_);
    const auto rows = db_->query("SELECT params FROM service_chain_requests WHERE service = ? AND chain = ? AND call = ?", {key.service, key.chain, key.call});
    lock.unlock();
    if (rows.empty()) return std::nullopt;
    try {
        return portus::Json::parse(rows.front().text("params"));
    } catch (const portus::JsonError&) {
        return std::nullopt;
    }
}

void ChainLedger::remember_job(const portus::ChainKey& key, const std::string& job_id) {
    const std::lock_guard lock(mutex_);
    db_->exec("INSERT OR REPLACE INTO service_chain_jobs (service, chain, call, job_id) VALUES (?, ?, ?, ?)", {key.service, key.chain, key.call, job_id});
}

std::optional<std::string> ChainLedger::job_of(const portus::ChainKey& key) {
    const std::lock_guard lock(mutex_);
    const auto rows = db_->query("SELECT job_id FROM service_chain_jobs WHERE service = ? AND chain = ? AND call = ?", {key.service, key.chain, key.call});
    if (rows.empty()) return std::nullopt;
    return rows.front().text("job_id");
}

std::vector<portus::ChainRecord> ChainLedger::load() {
    std::vector<portus::ChainRecord> out;
    std::unique_lock lock(mutex_);
    const auto rows = db_->query("SELECT * FROM service_chains");
    lock.unlock();
    for (const store::Row& row : rows) {
        if (auto record = read(row.text("record"))) out.push_back(*std::move(record));
        else forget({row.text("service"), row.text("chain"), row.text("call")});
    }
    return out;
}

} // namespace revisor::wire
