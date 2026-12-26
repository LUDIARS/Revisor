// Domain: service-link
#include "wire/link_host.hpp"

#include <portus/util.hpp>

#include <chrono>
#include <cstdint>
#include <exception>
#include <map>
#include <utility>

namespace revisor::wire {
namespace {

constexpr std::chrono::seconds kLastSaveLimit{5};
/** A close may wait for a merge; the others go on beside it. */
constexpr std::size_t kWriters = 4;

} // namespace

LinkHost::LinkHost(LinkHostOptions options)
    : log_(options.log), ledger_(options.state_path, options.target), journal_(options.state_path, options.target),
      merges_(std::move(options.merges), options.log), reviews_(std::move(options.reviews), ledger_, journal_, options.log),
      queries_(std::move(options.queries), options.log), writers_(kWriters), chains_(make_service()) {
    std::vector<celeritas::ChainEntrance> entrances = reviews_.entrances();
    entrances.push_back(merges_.entrance());
    for (celeritas::ChainEntrance& query : queries_.entrances()) entrances.push_back(std::move(query));
    std::vector<celeritas::Operation> operations = chains_->operations(std::move(entrances));
    for (const portus::ChainRecord& record : ledger_.load()) take_back(record);
    take_up_when_read(operations);
    for (celeritas::Operation& write : write_operations(std::move(options.writes), options.reads, writers_, options.log)) operations.push_back(std::move(write));
    for (celeritas::Operation& read : read_operations(std::move(options.reads), options.log)) operations.push_back(std::move(read));
    merges_.start(ends_.watching(chains_->advancer()));
    reviews_.start(ends_.watching(chains_->advancer()));
    queries_.start(chains_->advancer()); // nothing of theirs is written
    link_ = std::make_unique<ServiceLink>(ServiceLinkOptions{.config = std::move(options.config),
                                                             .operations = std::move(operations),
                                                             .log = std::move(options.log),
                                                             .local_name = std::move(options.local_name),
                                                             .cernere_local_name = std::move(options.cernere_local_name)});
}

void LinkHost::take_back(const portus::ChainRecord& record) {
    for (const portus::ChainOperation& declared : {MergeChains::declaration(), ReviewOrders::submit_declaration(), ReviewOrders::review_declaration()}) {
        if (record.operation != declared.operation) continue;
        // A merge ended with the server; a review did not.
        if (record.finished_at_ms || declared.operation == MergeChains::declaration().operation) {
            if (chains_->restore(record, declared)) return;
        } else if (record.deadline_ms > portus::now_ms()) {
            reviews_.resume(record);
            return;
        }
        break;
    }
    ledger_.forget(record.key);
}

void LinkHost::take_up_when_read(std::vector<celeritas::Operation>& operations) {
    using Handle = decltype(celeritas::Operation::handle);
    std::map<std::uint16_t, Handle> starts;
    for (const celeritas::Operation& operation : operations) {
        for (const portus::ChainOperation& declared : {ReviewOrders::submit_declaration(), ReviewOrders::review_declaration()}) {
            if (operation.number == declared.operation) starts.emplace(operation.number, operation.handle);
        }
    }
    for (celeritas::Operation& operation : operations) {
        if (operation.number != portus::kReadChainOperation) continue;
        operation.handle = [this, starts = std::move(starts), read = std::move(operation.handle)](celeritas::Request&& request, const celeritas::Reply& reply) {
            if (auto left = reviews_.left_request(request)) return starts.at(left->operation)(*std::move(left), reply);
            read(std::move(request), reply);
        };
        return;
    }
}

std::unique_ptr<celeritas::ChainService> LinkHost::make_service() {
    celeritas::ChainServiceOptions options;
    options.save = [this](const portus::ChainRecord& record) {
        try {
            ledger_.save(record);
            ends_.saved(record);
            return true;
        } catch (const std::exception& error) {
            log_("Revisor service link: a chain cannot be kept: " + std::string(error.what()));
            return false;
        }
    };
    options.forget = [this](const portus::ChainKey& key) {
        ends_.forgotten(key);
        try {
            ledger_.forget(key);
        } catch (const std::exception& error) {
            log_("Revisor service link: a chain cannot be deleted: " + std::string(error.what()));
        }
    };
    options.log = [this](const std::string& line) { log_("Revisor service link: " + line); };
    return std::make_unique<celeritas::ChainService>(std::move(options));
}

void LinkHost::stop() {
    if (link_) link_->stop();
    merges_.stop();
    reviews_.stop();
    queries_.stop();
    writers_.stop();
    ends_.wait(kLastSaveLimit);
    chains_->stop();
}

} // namespace revisor::wire
