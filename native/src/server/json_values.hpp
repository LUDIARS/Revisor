// Domain: ui-http-boundary
// JSON values the way the Node handlers build and read them. Internal to server/.
#pragma once

#include "lapilli/json.hpp"

#include <initializer_list>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace revisor::server::detail {

using lapilli::Json;

/** Drops undefined object members, at every depth. */
void prune(Json& value);
/** An object literal. */
Json object_of(std::initializer_list<std::pair<const char*, Json>> members);
/** An argument list. */
Json args_of(std::initializer_list<Json> values);
/** `value ?? fallback` */
Json or_default(Json value, Json fallback);
/** Whether a value that may be undefined is truthy. */
bool truthy_value(const Json& value);
/** The text, or null. */
Json nullable(const std::optional<std::string>& value);
Json string_array(const std::vector<std::string>& values);
/** `object[key] ?? null` */
Json value_or_null(const Json& object, const char* key);
/** `object[key]`, undefined when the key is missing. */
Json value_or_undefined(const Json& object, const char* key);
/** `${value}` for a template literal. */
std::string template_text(const Json& value);

} // namespace revisor::server::detail
