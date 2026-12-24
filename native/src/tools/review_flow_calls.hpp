// Domain: native-parity
// The stage 5c calls of `revisor-native review-tools`: the review pipeline helpers
// (worker/review_flow.hpp) and the PR review runner (worker/review_runner.hpp), for
// native/tests/parity/review-flow-parity.mjs.
//
// The calls that take model, test, analysis or HTTP work run it on scripted fakes: `script.queues`
// holds, per operation (review, tests, analyze, initialAnalyze, security, antipatterns, transport,
// process, subjects), the items it answers with in order, and `script.defaults` the item for an empty
// queue. An item is { result, throw, write }: `write` puts files under the operation's cwd before it
// answers, `throw` fails it with that message. The answer carries every call and event the fakes saw
// as `records`, next to `result` or `error`.
#pragma once

#include "lapilli/json.hpp"

#include <optional>
#include <string>

namespace revisor::tools {

/** The value of a 5c call, or nullopt when `name` is not one. */
std::optional<lapilli::Json> review_flow_call(const std::string& name, const lapilli::Json& args);

} // namespace revisor::tools
