// Domain: review-plan
// What Concordia knows about the author's session: src/concordia-context.mjs.
#pragma once

#include "lapilli/json.hpp"
#include "worker/loopback_http.hpp"

#include <optional>
#include <string>

namespace revisor::worker {

using lapilli::Json;

/** String#slice(-units) in UTF-16 code units. */
std::string slice_tail_units(const std::string& utf8, std::size_t units);
/** optionalConcordiaUrl(cwd, enabled). */
std::optional<std::string> optional_concordia_url(const std::string& cwd, const Json* enabled);
/** loadConcordiaContext({ baseUrl, repository, headRef, transport }): the context or null. */
Json load_concordia_context(const std::optional<std::string>& base_url, const Json* repository, const Json* head_ref,
                            const HttpTransport& transport);
/** targetDomainQuestion(repository, number). */
std::string target_domain_question(const Json* repository, const Json* number);

} // namespace revisor::worker
