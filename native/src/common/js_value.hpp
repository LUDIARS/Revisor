// Domain: node-semantics
// Small helpers for building JSON values the way the Node code's objects come out.
#pragma once

#include "lapilli/json.hpp"

#include <cmath>
#include <cstdint>
#include <stdexcept>
#include <algorithm>
#include <string>
#include <utility>
#include <vector>

namespace revisor::js {

using lapilli::Json;

/** A JS number as JSON: an integer when it is one (and safe), otherwise a double. */
inline Json number(double value) {
    if (std::isfinite(value) && std::floor(value) == value && std::fabs(value) <= 9007199254740991.0)
        return Json(static_cast<std::int64_t>(value));
    return Json(value);
}

/** A JS error the eval layer reports with its constructor name (TypeError, RangeError, Error). */
class ThrownError : public std::runtime_error {
public:
    ThrownError(std::string name, const std::string& message) : std::runtime_error(message), name_(std::move(name)) {}
    [[nodiscard]] const std::string& name() const noexcept { return name_; }

private:
    std::string name_;
};

[[noreturn]] inline void throw_type_error(const std::string& message) { throw ThrownError("TypeError", message); }

/** True for a key that is a canonical array index ("0", "12", not "01" or "-1"). */
inline bool is_array_index(const std::string& key) {
    if (key.empty() || key.size() > 10) return false;
    if (key.size() > 1 && key[0] == '0') return false;
    for (char c : key)
        if (c < '0' || c > '9') return false;
    return std::stoull(key) < 4294967295ull;
}

/** Object.keys order of a parsed object: array indices ascending, then the rest as written. */
inline std::vector<std::string> own_keys(const Json& object) {
    std::vector<std::pair<unsigned long long, std::string>> indices;
    std::vector<std::string> rest;
    for (auto it = object.begin(); it != object.end(); ++it) {
        if (is_array_index(it.key())) indices.emplace_back(std::stoull(it.key()), it.key());
        else rest.push_back(it.key());
    }
    std::sort(indices.begin(), indices.end());
    std::vector<std::string> keys;
    for (auto& [n, key] : indices) keys.push_back(std::move(key));
    for (auto& key : rest) keys.push_back(std::move(key));
    return keys;
}

/** A plain object in the JS sense: a non-null object that is not an array. */
inline bool is_plain_object(const Json& value) { return value.is_object(); }

/** The names Object.prototype gives every object, so `key in {}` is true for them. */
inline bool is_object_prototype_key(const std::string& key) {
    static const char* const names[] = {"constructor", "hasOwnProperty", "isPrototypeOf", "propertyIsEnumerable",
                                        "toString", "toLocaleString", "valueOf", "__proto__", "__defineGetter__",
                                        "__defineSetter__", "__lookupGetter__", "__lookupSetter__"};
    for (const char* name : names)
        if (key == name) return true;
    return false;
}

} // namespace revisor::js
