// Domain: service-link
// @spec サービス間の接続
// local-pr.list and local-pr.read for other services (spec/interface/local-pr.md). The records are the ones the HTTP
// API answers with; the analysis and the text of the review stay out, and a list comes in pages.
#pragma once

#include "wire/contract.hpp"

#include "lapilli/json.hpp"

#include <celeritas/operation.hpp>

#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace revisor::wire {

/** Called from several threads; each outlives the operations. */
struct ReadSources {
    /** Hands over the decided records of all pull requests, without a copy. The reader must not keep them. */
    std::function<void(const std::function<void(const lapilli::Json& pull_requests)>& reader)> pull_requests;
    /** The decided record of one pull request, or null. */
    std::function<lapilli::Json(const std::string& id)> pull_request;
    /** The chain of the pull request's review that is under way. */
    std::function<std::optional<std::string>(const std::string& id)> review_chain;
};

std::vector<celeritas::Operation> read_operations(ReadSources sources, const Log& log);

} // namespace revisor::wire
