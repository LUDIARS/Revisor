// Domain: pr-notification
// Small readers that LocalPrReporter and the notices share. Internal to worker/.
#pragma once

#include "lapilli/json.hpp"

#include <string>
#include <string_view>
#include <vector>

namespace revisor::worker::reporter_values {

using lapilli::Json;

const Json* member(const Json* object, std::string_view key);
/** obj[key] = value unless value is undefined (a missing key stays missing, as JSON drops it). */
void put(Json& object, const std::string& key, const Json* value);
/** `value ?? fallback`. */
Json value_or(const Json* value, Json fallback);
/** The pointer form of a value that may be undefined. */
const Json* ptr(const Json& value);
std::string lower_string(const Json* value);
std::vector<Json> array_items(const Json* value);
/** Whether two commit SHAs are the same, ignoring case. */
bool same_head(const Json* left, const Json* right);

} // namespace revisor::worker::reporter_values
