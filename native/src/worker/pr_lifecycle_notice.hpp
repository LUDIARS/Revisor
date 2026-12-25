// Domain: pr-notification
// The lifecycle message of a local PR, for Discord and the PR's event log: src/pr-lifecycle-notice.mjs.
#pragma once

#include "lapilli/json.hpp"

#include <string>

namespace revisor::worker {

using lapilli::Json;

/** pullRequestLifecycleMessage(event, pullRequest). Throws TypeError on an unknown event. */
std::string pull_request_lifecycle_message(const Json* event, const Json* pull_request);
/** pullRequestLifecycleTone(event). */
std::string pull_request_lifecycle_tone(const Json* event);

} // namespace revisor::worker
