// Domain: service-link
#include "wire/link_host.hpp"

#include <chrono>
#include <exception>
#include <utility>

namespace revisor::wire {
namespace {

constexpr std::chrono::seconds kLastSaveLimit{5};

} // namespace

LinkHost::LinkHost(LinkHostOptions options)
    : log_(options.log), ledger_(options.state_path, options.target), merges_(std::move(options.merges), options.log), chains_(make_service()) {
    std::vector<celeritas::Operation> operations = chains_->operations({merges_.entrance()});
    for (const portus::ChainRecord& record : ledger_.load()) {
        if (record.operation != MergeChains::declaration().operation || !chains_->restore(record, MergeChains::declaration())) ledger_.forget(record.key);
    }
    for (celeritas::Operation& read : read_operations(std::move(options.reads), options.log)) operations.push_back(std::move(read));
    merges_.start(ends_.watching(chains_->advancer()));
    link_ = std::make_unique<ServiceLink>(ServiceLinkOptions{.config = std::move(options.config),
                                                             .operations = std::move(operations),
                                                             .log = std::move(options.log),
                                                             .local_name = std::move(options.local_name),
                                                             .cernere_local_name = std::move(options.cernere_local_name)});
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
    ends_.wait(kLastSaveLimit);
    chains_->stop();
}

} // namespace revisor::wire
