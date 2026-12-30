// Domain: service-link
// @spec サービス間の接続
// The writes that answer once: local-pr.promote, local-pr.close and local-pr.verification.record
// (spec/interface/local-pr.md). They are the calls of the HTTP API, under the names and the errors of the contract.
#pragma once

#include "wire/contract.hpp"
#include "wire/crew.hpp"
#include "wire/reads.hpp"

#include "lapilli/json.hpp"

#include <celeritas/operation.hpp>

#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace revisor::wire {

/** Called from several threads; each outlives the operations. Throw js::ThrownError with a code for what cannot be done. */
struct WriteSources {
    /** localPrService.promotePullRequest: the record. */
    std::function<lapilli::Json(const std::string& id, const std::optional<std::string>& session_id)> promote;
    /** localPrService.closePullRequest: the record. May wait for the merge of another pull request. */
    std::function<lapilli::Json(const std::string& id, const std::string& reason)> close;
    /** localPrService.recordExternalVerification: the decided record. */
    std::function<lapilli::Json(const std::string& id, const lapilli::Json& verification)> record_verification;
};

/** `crew` outlives the operations. */
std::vector<celeritas::Operation> write_operations(WriteSources sources, const ReadSources& reads, Crew& crew, const Log& log);

} // namespace revisor::wire
