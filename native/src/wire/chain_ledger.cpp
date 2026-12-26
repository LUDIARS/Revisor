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
}

void ChainLedger::save(const portus::ChainRecord& record) {
    db_->exec("INSERT INTO service_chains (service, chain, call, record) VALUES (?, ?, ?, ?)\n"
              "ON CONFLICT (service, chain, call) DO UPDATE SET record = excluded.record",
              {record.key.service, record.key.chain, record.key.call, portus::to_json(record).dump()});
}

void ChainLedger::forget(const portus::ChainKey& key) {
    db_->exec("DELETE FROM service_chains WHERE service = ? AND chain = ? AND call = ?", {key.service, key.chain, key.call});
}

std::vector<portus::ChainRecord> ChainLedger::load() {
    std::vector<portus::ChainRecord> out;
    for (const store::Row& row : db_->query("SELECT * FROM service_chains")) {
        if (auto record = read(row.text("record"))) out.push_back(*std::move(record));
        else forget({row.text("service"), row.text("chain"), row.text("call")});
    }
    return out;
}

} // namespace revisor::wire
