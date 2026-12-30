// Domain: service-link
#include "wire/link_host.hpp"

#include <exception>
#include <utility>

namespace revisor::wire {
namespace {

/** A close may wait for a merge; the others go on beside it. */
constexpr std::size_t kWriters = 4;

} // namespace

LinkHost::LinkHost(LinkHostOptions options)
    : log_(options.log), ledger_(options.state_path, options.target), journal_(options.state_path, options.target),
      merges_(std::move(options.merges), options.log), reviews_(std::move(options.reviews), ledger_, journal_, options.log),
      queries_(std::move(options.queries), options.log), writers_(kWriters),
      feed_(std::move(options.state_mark), options.state_times), waiters_(kStateWaits), chains_(make_service()) {
    std::vector<celeritas::ChainEntrance> entrances = reviews_.entrances();
    entrances.push_back(merges_.entrance());
    for (celeritas::ChainEntrance& query : queries_.entrances()) entrances.push_back(std::move(query));
    std::vector<celeritas::Operation> operations = chains_->operations(std::move(entrances));
    for (const portus::ChainRecord& record : ledger_.load()) take_back(record);
    for (celeritas::Operation& write : write_operations(std::move(options.writes), options.reads, writers_, options.log)) operations.push_back(std::move(write));
    for (celeritas::Operation& read : read_operations(std::move(options.reads), options.log)) operations.push_back(std::move(read));
    operations.push_back(state_wait_operation(feed_, waiters_, options.log));
    merges_.start(chains_->advancer());
    reviews_.start(chains_->advancer());
    queries_.start(chains_->advancer());
    link_ = std::make_unique<ServiceLink>(ServiceLinkOptions{.config = std::move(options.config),
                                                             .operations = std::move(operations),
                                                             .log = std::move(options.log),
                                                             .local_name = std::move(options.local_name),
                                                             .cernere_local_name = std::move(options.cernere_local_name)});
}

void LinkHost::take_back(const portus::ChainRecord& record) {
    // A merge ended with the server; a review did not.
    if (!record.finished_at_ms && reviews_.resume(record, *chains_)) return;
    for (const portus::ChainOperation& declared : {MergeChains::declaration(), ReviewOrders::submit_declaration(), ReviewOrders::review_declaration()}) {
        if (record.operation == declared.operation && chains_->restore(record, declared)) return;
    }
    ledger_.forget(record.key);
}

std::unique_ptr<celeritas::ChainService> LinkHost::make_service() {
    celeritas::ChainServiceOptions options;
    options.save = [this](const portus::ChainRecord& record) {
        try {
            ledger_.save(record);
            return true;
        } catch (const std::exception& error) {
            log_("Revisor service link: a chain cannot be kept: " + std::string(error.what()));
            return false;
        }
    };
    options.forget = [this](const portus::ChainKey& key) {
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
    // The link still answers what it has taken for a moment. Nothing new begins in the meantime.
    merges_.close();
    reviews_.close();
    queries_.close();
    feed_.close();
    if (link_) link_->stop();
    merges_.stop();
    reviews_.stop();
    queries_.stop();
    writers_.stop();
    waiters_.stop();
    chains_->stop(); // after it has written what is not written yet
}

} // namespace revisor::wire
