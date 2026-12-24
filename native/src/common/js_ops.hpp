// Domain: node-semantics
// JS operators over parsed JSON, for the decision logic that reads stored PR records.
//
// A `const Json*` stands for a JS value: nullptr is undefined, a JSON null is null. Property
// reads follow optional chaining (`a?.b`), so reading through undefined, null or a non-object
// gives undefined. Only the parts of the language the ported modules touch are here.
#pragma once

#include "lapilli/json.hpp"

#include <string>
#include <string_view>

namespace revisor::js {

using lapilli::Json;

/** `object?.[key]`: undefined unless `object` is a JSON object that has `key`. */
const Json* get(const Json* object, std::string_view key);
/** `object.key` without `?.`: throws the TypeError V8 throws when `object` is undefined or null. */
const Json* get_strict(const Json* object, std::string_view key, std::string_view expression);

/** ToBoolean. */
bool truthy(const Json* value);
/** `value === undefined || value === null`. */
inline bool nullish(const Json* value) { return value == nullptr || value->is_null(); }
/** `value ?? fallback` (the fallback must outlive the result). */
inline const Json* coalesce(const Json* value, const Json* fallback) { return nullish(value) ? fallback : value; }

/** `typeof value === "string"` and its contents. */
bool is_string(const Json* value);
/** `typeof value === "number"` (a JSON number). */
bool is_number(const Json* value);
/** `Array.isArray(value)`. */
inline bool is_array(const Json* value) { return value != nullptr && value->is_array(); }

/** `value === "text"`. */
bool equals(const Json* value, std::string_view text);
/** `left === right` for two values that come from JSON (objects are never identical). */
bool strict_equals(const Json* left, const Json* right);

/** String(value), as a template literal writes it. */
std::string to_string(const Json* value);
/** ToNumber(value). */
double to_number(const Json* value);
/** Number#toString() for a double. */
std::string number_to_string(double value);
/** Math.round. */
double math_round(double value);

/** Array#join: null and undefined items write nothing. */
std::string join(const Json& array, std::string_view separator);
/** Array#includes on a JSON array (SameValueZero; objects never match). */
bool includes(const Json& array, const Json* value);
/** String#slice(0, units) in UTF-16 code units. */
std::string slice_units(std::string_view utf8, std::size_t units);
/** Math.min / Math.max over two numbers, NaN-propagating, with -0 below +0. */
double math_min(double left, double right);
double math_max(double left, double right);

/** `value.length` for a string (UTF-16 units) or an array; NaN-free undefined otherwise. */
const Json* length_of(const Json* value, Json& storage);

} // namespace revisor::js
