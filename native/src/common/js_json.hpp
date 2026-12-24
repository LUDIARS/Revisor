// Domain: node-semantics
// JSON.parse and the object operations the state store performs on parsed records.
//
// Objects are lapilli::Json (nlohmann::ordered_json), so property order is insertion order the way
// a JavaScript object keeps it (array-index keys first, which order_like_js restores after a parse).
// Assigning an existing key keeps its position, as `{ ...a, ...b }` and `a.k = v` do in JavaScript.
#pragma once

#include "lapilli/json.hpp"

#include <optional>
#include <string>
#include <string_view>

namespace revisor::js {

using lapilli::Json;

/** JSON.parse(text) without size limits (stored records reach tens of MB). Throws ThrownError("SyntaxError"). */
Json parse_json(std::string_view text);
/** Moves array-index keys of every object to the front in ascending order, as JS objects hold them. */
void order_object_keys(Json& value);

/** `{ ...target, ...source }` written into target (a non-object source spreads nothing). */
void spread_into(Json& target, const Json& source);
/** `({ ...value })`: a copy of an object's own keys; arrays spread their indices; anything else gives {}. */
Json spread_copy(const Json& value);
/** Object.hasOwn(object, key) for a JSON object. */
bool has_own(const Json& object, std::string_view key);
/** Removes `key` from an object (destructuring `{ key, ...rest }`). */
void erase_key(Json& object, std::string_view key);

/**
 * String#localeCompare with the default (ICU root) collation, for the texts Revisor sorts:
 * ASCII compares as ICU does (punctuation, then digits, then letters; case only breaks ties,
 * lower before upper; control characters are ignored). Other characters compare by code point
 * after the ASCII letters (ICU interleaves them; documented as a known difference).
 */
int locale_compare(std::string_view left, std::string_view right);

} // namespace revisor::js
