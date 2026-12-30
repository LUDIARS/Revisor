// Domain: local-pr-lifecycle
// JSON values the way src/local-pr-service.mjs reads and writes them, shared by the files of LocalPrService.
// Internal to service/.
#pragma once

#include "lapilli/json.hpp"

#include <exception>
#include <initializer_list>
#include <string>
#include <string_view>

namespace revisor::service::detail {

using lapilli::Json;

/** How often a review whose head moved is queued again before a person has to look. */
inline constexpr int kStaleRequeueLimit = 2;

/** throw new Error(message), with a code of common/failure_code.hpp. */
[[noreturn]] void fail(const std::string& message, const char* code = "");
/** `undefined`: a discarded Json. */
Json undefined();
const Json& json_true();
/** Whether the value is undefined or null. */
bool missing(const Json& value);
const Json* get(const Json& object, std::string_view key);
std::string text(const Json* value);
/** Sets `key` when the source has it (a present null stays null, an absent value stays absent). */
void put(Json& target, const char* key, const Json* value);
/** `value ?? fallback`. */
Json coalesce(const Json* value, Json fallback);
/** "fast" or "standard". */
std::string normalize_review_lane(const Json* value);
Json array_of(std::initializer_list<Json> values);
std::string error_message(const std::exception& error);
/** Whether a review of the PR is queued or running. */
bool in_flight(const Json& pull_request);

} // namespace revisor::service::detail
