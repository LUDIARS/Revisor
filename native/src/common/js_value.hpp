// Small helpers for building JSON values the way the Node code's objects come out.
#pragma once

#include "lapilli/json.hpp"

#include <cmath>
#include <cstdint>
#include <stdexcept>
#include <string>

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

} // namespace revisor::js
