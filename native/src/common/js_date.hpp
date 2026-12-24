// Domain: node-semantics
// @spec SPEC-NATIVE-NODE-DATE
// The part of JavaScript's Date the ported logic uses: Date.now() and the two UTC texts.
#pragma once

#include <string>

namespace revisor::js {

/** Date.now(). */
long long now_millis();

/** new Date(ms).toISOString(). */
std::string iso_time(long long ms);

/** new Date().toISOString(). */
std::string iso_now();

/** new Date(ms).toUTCString(), which is also the HTTP date format. */
std::string utc_time(long long ms);

} // namespace revisor::js
