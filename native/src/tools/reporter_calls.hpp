// Domain: native-parity
// The stage 5d reporter calls of `revisor-native review-tools` (worker/local_reporter.hpp), for
// native/tests/parity/local-reporter-parity.mjs.
//
// `reporterSession` runs a list of reporter steps over an in-memory scripted store:
//   { records: { <id>: <pull request> }, events: bool,
//     options: { afterCompleted, notifyCompletion, notifyReviewStatus: "record" | "throw" },
//     requeue: "record" | "throw", notify: "<status>" | "throw", steps: [{ method, args }] }
// The clock answers 2026-12-01T00:00:01.000Z, then one second later on every call, so the order
// of its calls compares too. The answer holds each step's
// { value } or { error }, every store call and callback in `records`, and the final `store`.
#pragma once

#include "lapilli/json.hpp"

#include <optional>
#include <string>

namespace revisor::tools {

/** The value of a 5d reporter call, or nullopt when `name` is not one. */
std::optional<lapilli::Json> reporter_call(const std::string& name, const lapilli::Json& args);

} // namespace revisor::tools
