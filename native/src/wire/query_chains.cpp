// Domain: service-link
#include "wire/query_chains.hpp"

#include "common/failure_code.hpp"
#include "common/js_ops.hpp"
#include "common/js_value.hpp"
#include "wire/params.hpp"

#include <portus/chain_message.hpp>

#include <algorithm>
#include <utility>

namespace revisor::wire {

using portus::ChainProblem;
using portus::ChainTree;
using portus::Json;
using portus::UnitEffect;
using Record = lapilli::Json;

namespace {

constexpr std::size_t kThreads = 8;
constexpr std::size_t kChainsAtOnce = 4;
constexpr std::size_t kMaxServices = 32;
constexpr std::size_t kMaxVersionName = 256;
/** What an answer holds at most; together they stay below the limit of one `data`. */
constexpr std::size_t kMaxCommits = 1000;
constexpr std::size_t kMaxCommitBytes = std::size_t{128} * 1024;
constexpr std::size_t kMaxPullRequests = 500;
constexpr std::size_t kMaxPullRequestBytes = std::size_t{64} * 1024;
constexpr std::size_t kMaxMarkdown = std::size_t{48} * 1024;

portus::ChainOperation declaration(OperationNumber number, const char* name, std::int64_t timeout_ms, std::size_t units) {
    portus::ChainOperation out;
    out.operation = static_cast<std::uint16_t>(number);
    out.contract_version = kContractVersion;
    out.root_name = name;
    out.wait_ms = 1'000;
    out.timeout_ms = timeout_ms;
    out.retain_ms = 600'000;
    out.cancellable = true;
    out.read_only = true;
    out.required_units = units;
    out.required_depth = units > 1 ? 2 : 1;
    return out;
}

std::optional<std::string> version_of(const Json& params, const char* name) {
    std::optional<std::string> out = optional_text(params, name, kMaxVersionName);
    if (out && out->front() == '-') refuse_params(std::string(name) + " is not a version");
    return out;
}

/** The first items that fit. */
Json head_of(const Record& items, std::size_t max_items, std::size_t max_bytes, bool& truncated) {
    Json out = Json::array();
    std::size_t bytes = 0;
    std::size_t taken = 0;
    for (const Record& item : items) {
        Json value = to_wire(item);
        bytes += value.dump().size();
        if (taken == max_items || bytes > max_bytes) {
            truncated = true;
            break;
        }
        out.push_back(std::move(value));
        ++taken;
    }
    return out;
}

/** Whole lines, as many as fit. */
std::string head_of(const std::string& text, std::size_t max_bytes, bool& truncated) {
    if (text.size() <= max_bytes) return text;
    truncated = true;
    const std::size_t end = text.rfind('\n', max_bytes);
    return end == std::string::npos ? std::string() : text.substr(0, end);
}

Json changes_data(const Record& changes) {
    bool truncated = false;
    Json out = Json::object({{"from", to_wire(changes["from"])}, {"to", to_wire(changes["to"])}});
    out.set("commits", head_of(changes["commits"], kMaxCommits, kMaxCommitBytes, truncated));
    out.set("pullRequests", head_of(changes["pullRequests"], kMaxPullRequests, kMaxPullRequestBytes, truncated));
    out.set("markdown", head_of(text_of(changes, "markdown"), kMaxMarkdown, truncated));
    out.set("notice", text_of(changes, "notice"));
    out.set("truncated", truncated);
    return out;
}

/** The names, each once. */
std::vector<std::string> services_of(const Json& params) {
    known_members(params, {"ctx", "services"});
    const Json* listed = params.find("services");
    if (listed == nullptr || !listed->is_array() || listed->items().empty() || listed->items().size() > kMaxServices) refuse_params("services is not valid");
    std::vector<std::string> out;
    for (const Json& name : listed->items()) {
        // A comma would make it several names.
        if (!name.is_string() || name.as_string().empty() || name.as_string().size() > 128 || name.as_string().find(',') != std::string::npos) {
            refuse_params("services is not valid");
        }
        if (std::ranges::find(out, name.as_string()) == out.end()) out.push_back(name.as_string());
    }
    return out;
}

} // namespace

struct QueryChains::Changes {
    std::string repository_id;
    std::optional<std::string> from;
    std::optional<std::string> to;
    std::shared_ptr<void> place{};

    static Changes read(const Json& params) {
        known_members(params, {"ctx", "repositoryId", "from", "to"});
        return {required_text(params, "repositoryId", 256), version_of(params, "from"), version_of(params, "to")};
    }
};

struct QueryChains::Versions {
    portus::ChainKey key;
    std::vector<std::string> services;
    std::vector<std::string> units;
    std::shared_ptr<void> place;
    std::atomic<std::size_t> left{0};
    std::atomic<int> failed{0};
};

QueryChains::QueryChains(QuerySources sources, Log log) : sources_(std::move(sources)), log_(std::move(log)), crew_(kThreads) {}

void QueryChains::start(celeritas::ChainService::Advance advance) { advance_ = std::move(advance); }

std::shared_ptr<void> QueryChains::take_place(const Counter& counter) {
    ++*counter;
    return {counter.get(), [counter](void*) { --*counter; }};
}

std::vector<celeritas::ChainEntrance> QueryChains::entrances() {
    std::vector<celeritas::ChainEntrance> out;
    out.push_back({.declaration = declaration(OperationNumber::RepositoryChangesRead, "repository-changes-read", 120'000, 1),
                   .errors = contract_errors(),
                   .check = [this](const celeritas::Request& request) {
                       return check(request, changes_, [this](const Json& params) {
                           if (!sources_.repository(Changes::read(params).repository_id).is_object()) {
                               throw Refused(ErrorCode::RepositoryNotFound, false, "the repository is not registered");
                           }
                       });
                   },
                   .begin = [this](const portus::ChainKey& key, const celeritas::Request& request) { begin_changes(key, request.params); }});
    out.push_back({.declaration = declaration(OperationNumber::ServiceVersionRead, "service-version-read", 30'000, kMaxServices + 1),
                   .errors = contract_errors(),
                   .check = [this](const celeritas::Request& request) {
                       return check(request, versions_, [](const Json& params) { (void)services_of(params); });
                   },
                   .begin = [this](const portus::ChainKey& key, const celeritas::Request& request) { begin_versions(key, request.params); }});
    return out;
}

void QueryChains::close() {
    closed_ = true;
    crew_.close();
}

void QueryChains::stop() {
    close();
    crew_.stop();
}

std::optional<celeritas::Refusal> QueryChains::check(const celeritas::Request& request, const Counter& counter,
                                                     const std::function<void(const Json& params)>& look_at) {
    try {
        if (request.caller.service != "concordia") throw Refused(ErrorCode::Forbidden, false, "the service is not a caller of this operation");
        // The same request again: the ledger answers with the chain.
        if (is_known(request, advance_)) return std::nullopt;
        look_at(request.params);
        if (closed_) return celeritas::Refusal{.code = contract_errors().unavailable, .retryable = true, .message = "the server is stopping"};
        if (*counter >= kChainsAtOnce) {
            return celeritas::Refusal{.code = static_cast<std::uint16_t>(portus::ChainError::busy), .retryable = true, .message = "too many chains of this kind"};
        }
        return std::nullopt;
    } catch (const Refused& refused) {
        return to_refusal(refused);
    }
}

// ---- repository.changes.read ----

void QueryChains::begin_changes(const portus::ChainKey& key, const Json& params) {
    Changes order = Changes::read(params);
    order.place = take_place(changes_);
    (void)advance_(key, [](ChainTree& tree, std::int64_t now) { (void)tree.start(tree.call(), now); });
    crew_.post([this, key, order = std::move(order)] { read_changes(key, order); });
}

void QueryChains::read_changes(const portus::ChainKey& key, const Changes& order) {
    bool wanted = false;
    (void)advance_(key, [&](ChainTree& tree, std::int64_t now) {
        wanted = !tree.finished() && !tree.cancel_requested();
        if (!wanted) (void)tree.confirm_cancelled(tree.call(), UnitEffect::none, now);
    });
    if (!wanted) return;
    ChainProblem problem{"git-unavailable", true, std::nullopt};
    try {
        const Json data = changes_data(sources_.changes(sources_.repository(order.repository_id), order.from, order.to));
        (void)advance_(key, [&](ChainTree& tree, std::int64_t now) {
            (void)tree.set_data(data, now);
            (void)tree.finish(tree.call(), now, UnitEffect::none);
        });
        return;
    } catch (const js::ThrownError& error) {
        if (error.code() == failure_code::revision_not_found) problem = {"revision-not-found", false, std::nullopt};
        log_("Revisor service link: the changes of a repository cannot be read: " + std::string(error.what()));
    } catch (const std::exception& error) {
        log_("Revisor service link: the changes of a repository cannot be read: " + std::string(error.what()));
    }
    (void)advance_(key, [&](ChainTree& tree, std::int64_t now) { (void)tree.fail(tree.call(), problem, UnitEffect::none, now); });
}

// ---- service.version.read ----

void QueryChains::begin_versions(const portus::ChainKey& key, const Json& params) {
    const auto order = std::make_shared<Versions>();
    order->key = key;
    order->services = services_of(params);
    order->place = take_place(versions_);
    (void)advance_(key, [&](ChainTree& tree, std::int64_t now) {
        (void)tree.start(tree.call(), now);
        for (const std::string& service : order->services) {
            portus::UnitSpec spec;
            spec.name = "service";
            if (portus::chain_id_valid(service)) spec.key = service;
            spec.required = false;
            order->units.push_back(tree.add(tree.call(), spec, now).unit);
        }
        (void)tree.finish(tree.call(), now, UnitEffect::none);
    });
    order->left = order->units.size();
    for (std::size_t i = 0; i < order->units.size(); ++i) crew_.post([this, order, i] { read_version(*order, i); });
}

void QueryChains::read_version(Versions& order, std::size_t index) {
    const std::string& service = order.services[index];
    const std::string& unit = order.units[index];
    bool started = false;
    (void)advance_(order.key, [&](ChainTree& tree, std::int64_t now) { started = tree.start(unit, now) == portus::ChainChange::ok; });
    if (started) {
        Json rows = Json::array();
        std::optional<ChainProblem> problem;
        try {
            const Record found = sources_.versions(service);
            for (const Record& row : found.at("services")) {
                Record outline = row;
                outline.erase("cwd");
                rows.push_back(to_wire(outline));
                if (!js::truthy(js::get(js::get(&row, "running"), "reachable"))) problem = ChainProblem{"health-unreachable", true, std::nullopt};
            }
            if (rows.items().empty()) problem = ChainProblem{"service-unknown", false, std::nullopt};
        } catch (const std::exception& error) {
            log_("Revisor service link: the version of a service cannot be read: " + std::string(error.what()));
            problem = ChainProblem{"interrupted", true, std::nullopt};
        }
        if (problem) ++order.failed;
        (void)advance_(order.key, [&](ChainTree& tree, std::int64_t now) {
            (void)tree.set_result(unit, Json::object({{"requested", service}, {"services", rows}}));
            if (problem) (void)tree.fail(unit, *problem, UnitEffect::none, now);
            else (void)tree.finish(unit, now, UnitEffect::none);
        });
    }
    if (--order.left > 0) return;
    (void)advance_(order.key, [&](ChainTree& tree, std::int64_t now) {
        (void)tree.set_data(Json::object({{"services", static_cast<std::int64_t>(order.units.size())}, {"failed", order.failed.load()}}), now);
    });
}

} // namespace revisor::wire
