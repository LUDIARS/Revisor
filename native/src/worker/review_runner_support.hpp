// Domain: review-plan
// Small readers and checks that the files of the review runner share. Internal to worker/.
#pragma once

#include "lapilli/json.hpp"
#include "worker/workspace.hpp"

#include <functional>

namespace revisor::worker::detail {

using lapilli::Json;

/** value === true. */
bool is_true(const Json* value);
/** A JS value that may be undefined: a discarded Json stands for undefined. */
Json opt(const Json* value);
/** The pointer form of a value that may be undefined. */
const Json* ptr(const Json& value);
/** `value ?? fallback`. */
Json value_or(const Json* value, const Json& fallback);
/** leakage.totalFindings as a number. */
double findings_of(const Json& leakage);
/** Whether two change classifications name different kinds. */
bool change_kinds_differ(const Json* before, const Json* after);
/** reviewSecurityScan({ runSecurity, worktrees, leakage, ci, settings, plan }). */
Json review_security_scan(const std::function<Json(const Json&)>& run_security, const Worktrees& worktrees,
                          const Json& leakage, const Json& ci, const Json& settings, const Json& plan);

} // namespace revisor::worker::detail
