// Domain: service-link
// @spec サービス間の接続
// The reads that answer once: local-pr.list, local-pr.read and local-pr.report.read (spec/interface/local-pr.md), and
// repository.list (repository.md). The records are the ones the HTTP API answers with; the analysis and the text of the
// review stay out of them and come in parts, and a list of pull requests comes in pages.
#pragma once

#include "wire/contract.hpp"

#include "lapilli/json.hpp"

#include <celeritas/operation.hpp>

#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace revisor::wire {

/** The versions in force: { reviewPolicyVersion, decisionPolicyVersion, testDefinitionVersion }. */
using BasisOf = std::function<lapilli::Json(const std::string& repository)>;

/** Called from several threads; each outlives the operations. */
struct ReadSources {
    /** Hands over the decided records of all pull requests, without a copy. The reader must not keep them. */
    std::function<void(const std::function<void(const lapilli::Json& pull_requests)>& reader)> pull_requests;
    /** The decided record of one pull request, or null. */
    std::function<lapilli::Json(const std::string& id)> pull_request;
    /** The chain of the pull request's review that is under way. */
    std::function<std::optional<std::string>(const std::string& id)> review_chain;
    /** The registered repositories, with the outline of their proposals. */
    std::function<lapilli::Json()> repositories;
    /** The versions in force for the pull requests of a repository (worker/review_basis.hpp). */
    std::function<BasisOf()> basis_in_force;
};

/** The answer of local-pr.list to its params. Refuses what does not fit. */
portus::Json list_pull_requests(const ReadSources& sources, const portus::Json& params);

/** The pull request that `localPrId` or `number` names. Refuses when it is not there, or not exactly one of the two is given. */
lapilli::Json named_pull_request(const ReadSources& sources, const portus::Json& params);

std::vector<celeritas::Operation> read_operations(ReadSources sources, const Log& log);

} // namespace revisor::wire
