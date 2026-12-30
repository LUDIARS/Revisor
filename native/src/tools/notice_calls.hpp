// Domain: native-parity
// The stage 5e notice calls of `revisor-native review-tools` (worker/notices.hpp), for
// native/tests/parity/notice-parity.mjs.
//
// A call that posts takes its input as one object with `answers`: one { status } or { fail: true }
// per request, in order (a missing answer fails the request). The answer is { result, posts },
// each post { url, body } with the body parsed, so both sides compare what went out.
#pragma once

#include "lapilli/json.hpp"

#include <optional>
#include <string>

namespace revisor::tools {

/** The value of a 5e notice call, or nullopt when `name` is not one. */
std::optional<lapilli::Json> notice_call(const std::string& name, const lapilli::Json& args);

} // namespace revisor::tools
