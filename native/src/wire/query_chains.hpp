// Domain: service-link
// @spec repository.changes.read
// The reads that may take seconds, answered as chains: repository.changes.read and service.version.read
// (spec/interface/repository.md). They leave nothing behind, so a restart forgets them.
#pragma once

#include "wire/contract.hpp"
#include "wire/crew.hpp"

#include "lapilli/json.hpp"

#include <celeritas/chain_service.hpp>
#include <portus/chain_host.hpp>

#include <atomic>
#include <cstddef>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace revisor::wire {

/** Called from several threads; each outlives the chains. */
struct QuerySources {
    /** The registered repository, or null. */
    std::function<lapilli::Json(const std::string& id)> repository;
    /** collectRepositoryChanges. Throws js::ThrownError, with a code when a version is not one of the repository. */
    std::function<lapilli::Json(const lapilli::Json& repository, const std::optional<std::string>& from, const std::optional<std::string>& to)> changes;
    /** The entry of collectServiceVersions for one name: { requested, found, services }. */
    std::function<lapilli::Json(const std::string& service)> versions;
};

/** Thread-safety: thread-safe. */
class QueryChains {
public:
    QueryChains(QuerySources sources, Log log);
    ~QueryChains() { stop(); }
    QueryChains(const QueryChains&) = delete;
    QueryChains& operator=(const QueryChains&) = delete;

    std::vector<celeritas::ChainEntrance> entrances();
    /** Before the first request. */
    void start(celeritas::ChainService::Advance advance);
    /** Takes no more chains and drops the reads that have not begun. Does not wait. */
    void close();
    /** Closes, and waits for the reads that run. May be called again. */
    void stop();

private:
    struct Changes;
    struct Versions;
    /** How many chains of an operation are under way; a place is given back when its last holder is gone. */
    using Counter = std::shared_ptr<std::atomic<std::size_t>>;
    static std::shared_ptr<void> take_place(const Counter& counter);

    std::optional<celeritas::Refusal> check(const celeritas::Request& request, const Counter& counter,
                                            const std::function<void(const portus::Json& params)>& look_at);
    void begin_changes(const portus::ChainKey& key, const portus::Json& params);
    void read_changes(const portus::ChainKey& key, const Changes& order);
    void begin_versions(const portus::ChainKey& key, const portus::Json& params);
    void read_version(Versions& order, std::size_t index);

    const QuerySources sources_;
    const Log log_;
    celeritas::ChainService::Advance advance_;
    const Counter changes_ = std::make_shared<std::atomic<std::size_t>>(0);
    const Counter versions_ = std::make_shared<std::atomic<std::size_t>>(0);
    std::atomic<bool> closed_{false};
    Crew crew_;
};

} // namespace revisor::wire
