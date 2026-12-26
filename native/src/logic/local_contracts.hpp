// Domain: local-pr-lifecycle
// src/local-contracts.mjs: the request bodies the local API accepts (repository registration,
// PR submission, fast-lane promotion, review retry and an external verification), validated and
// normalized the same way. Also augur-block-timeout.mjs and review-lane.mjs, which they use.
#pragma once

#include "lapilli/json.hpp"

#include <string>
#include <string_view>

namespace revisor::logic {

inline constexpr double kDefaultAugurBlockTimeoutMs = 30 * 60'000;

/** validateAugurBlockTimeout(value); nullptr is undefined (the default). */
lapilli::Json validate_augur_block_timeout(const lapilli::Json* value);
/** reviewLaneFromOptIn(value, field): "standard" | "fast". */
std::string review_lane_from_opt_in(const lapilli::Json* value, std::string_view field = "fast_lane");
/** assertRepositoryWorkflow(value, label): throws RevisorError. */
std::string assert_repository_workflow(const lapilli::Json* value, std::string_view label = "workflow");

/** True where Date.parse(text) is a number, for text that starts with "YYYY-MM-DDT". */
bool iso_timestamp_parses(std::string_view text);

lapilli::Json validate_repository_registration(const lapilli::Json* body);
lapilli::Json repository_notify(const lapilli::Json* value);
lapilli::Json validate_pull_request_submission(const lapilli::Json* body);
lapilli::Json validate_fast_lane_promotion(const lapilli::Json* body);
lapilli::Json validate_review_retry(const lapilli::Json* body);
lapilli::Json validate_external_verification(const lapilli::Json* body);

} // namespace revisor::logic
