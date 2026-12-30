// Domain: local-pr-lifecycle
// What an executor returned and what it counts as: src/cloud-build/result-shape.mjs and classify.mjs.
#pragma once

#include "cli/context.hpp"

#include <optional>
#include <string>
#include <vector>

namespace revisor::cli::cloud_build {

bool accepted_classification(const Json* value);
Json rejected(const std::string& reason, const std::string& detail = {});
/** The verdict on a result, by the request it answers and the results already accepted. */
Json classify_result(const Json& raw, const Json* request, const std::optional<std::string>& log_bytes,
                     const std::vector<const Json*>& prior);

} // namespace revisor::cli::cloud_build
