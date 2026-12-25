// Domain: node-semantics
// Small helpers for building JSON values the way the Node code's objects come out.
#pragma once

#include "lapilli/json.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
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
    ThrownError(std::string name, const std::string& message, std::string code = {})
        : std::runtime_error(message), name_(std::move(name)), code_(std::move(code)) {}
    [[nodiscard]] const std::string& name() const noexcept { return name_; }
    /** One of common/failure_code.hpp, or empty. */
    [[nodiscard]] const std::string& code() const noexcept { return code_; }

private:
    std::string name_;
    std::string code_;
};

[[noreturn]] inline void throw_type_error(const std::string& message) { throw ThrownError("TypeError", message); }

/** The array index `key` canonically names ("0", "12", not "01" or "-1"); nullopt for any other key. */
inline std::optional<std::uint32_t> array_index(std::string_view key) {
    if (key.empty() || key[0] < '0' || key[0] > '9' || (key.size() > 1 && key[0] == '0')) return std::nullopt;
    std::uint32_t index = 0;
    const auto [end, error] = std::from_chars(key.data(), key.data() + key.size(), index);
    if (error != std::errc{} || end != key.data() + key.size() || index == 4294967295u) return std::nullopt;
    return index;
}

/** True for a key that is a canonical array index. */
inline bool is_array_index(std::string_view key) { return array_index(key).has_value(); }

/** Object.keys order of a parsed object: array indices ascending, then the rest as written. */
inline std::vector<std::string> own_keys(const Json& object) {
    std::vector<std::pair<std::uint32_t, std::string>> indices;
    std::vector<std::string> rest;
    for (auto it = object.begin(); it != object.end(); ++it) {
        if (const auto index = array_index(it.key())) indices.emplace_back(*index, it.key());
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
