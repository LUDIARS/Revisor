// Domain: local-pr-lifecycle
// src/external-verification.mjs: whether an external verification still covers the head.
#pragma once

#include "lapilli/json.hpp"

namespace revisor::logic {

/** externalVerificationClears(pullRequest); nullptr is undefined. */
bool external_verification_clears(const lapilli::Json* pull_request);
/** externalVerificationDecision(pullRequest): null, or the decision object. */
lapilli::Json external_verification_decision(const lapilli::Json* pull_request);

} // namespace revisor::logic
