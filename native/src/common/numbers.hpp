// Domain: node-semantics
// @spec SPEC-NATIVE-NODE-NUMBERS
// Reading integers out of text and moving sizes into narrower integer types, both checked.
#pragma once

#include "common/js_value.hpp"

#include <charconv>
#include <concepts>
#include <cstddef>
#include <optional>
#include <string_view>
#include <system_error>
#include <utility>

namespace revisor::js {

/** `text` as an integer when all of it is one (no spaces, no `+`) and it fits in T. */
template <std::integral T>
std::optional<T> parse_integer(std::string_view text) {
    T value{};
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (error != std::errc{} || end != text.data() + text.size()) return std::nullopt;
    return value;
}

/**
 * The integer `text` starts with, after spaces and an optional `+`; what follows it is ignored.
 * `used`, when given, receives how many bytes were read (0 without a value).
 */
template <std::integral T>
std::optional<T> parse_leading_integer(std::string_view text, std::size_t* used = nullptr) {
    if (used != nullptr) *used = 0;
    std::size_t at = text.find_first_not_of(" \t\n\v\f\r");
    if (at == std::string_view::npos) return std::nullopt;
    if (text[at] == '+') {
        ++at;
        if (at < text.size() && text[at] == '-') return std::nullopt;
    }
    T value{};
    const auto [end, error] = std::from_chars(text.data() + at, text.data() + text.size(), value);
    if (error != std::errc{}) return std::nullopt;
    if (used != nullptr) *used = static_cast<std::size_t>(end - text.data());
    return value;
}

/** `value` as To; throws a RangeError when To cannot hold it. */
template <std::integral To, std::integral From>
To narrow(From value) {
    if (!std::in_range<To>(value)) throw ThrownError("RangeError", "A size is out of range.");
    return static_cast<To>(value);
}

} // namespace revisor::js
