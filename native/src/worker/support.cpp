// Domain: review-plan
// @spec SPEC-NATIVE-NODE-VALUES
#include "worker/support.hpp"

#include "common/js_json.hpp"
#include "common/js_ops.hpp"
#include "common/js_value.hpp"

#include <cmath>

namespace revisor::worker::detail {

[[noreturn]] void type_error(const std::string& message) { js::throw_type_error(message); }

EnvList process_env() { return lapilli::process::current_environment(); }

std::optional<std::string> env_value(const EnvList& env, std::string_view key) {
    for (const auto& [name, value] : env)
        if (name == key) return value;
    return std::nullopt;
}

const Json* member(const Json* value, std::string_view key) { return js::get(value, key); }

/** JSON.parse(text) or nullopt. */
std::optional<Json> try_parse(const std::string& text) {
    try {
        return js::parse_json(text);
    } catch (...) {
        return std::nullopt;
    }
}

bool is_safe_integer(const Json* value) {
    if (value == nullptr || !value->is_number()) return false;
    const double number = value->get<double>();
    return std::isfinite(number) && std::trunc(number) == number && std::fabs(number) <= 9007199254740991.0;
}

bool is_integer(const Json* value) {
    if (value == nullptr || !value->is_number()) return false;
    const double number = value->get<double>();
    return std::isfinite(number) && std::trunc(number) == number;
}

/** The message of the TypeError reading `key` of undefined / null throws. */
[[noreturn]] void cannot_read(const Json* value, std::string_view key) {
    type_error(std::string("Cannot read properties of ") + (value == nullptr ? "undefined" : "null") + " (reading '" +
               std::string(key) + "')");
}

/** `value.key` where value must not be nullish. */
const Json* read_property(const Json* value, std::string_view key) {
    if (js::nullish(value)) cannot_read(value, key);
    return member(value, key);
}

/** Lines split on /\r?\n/. */
std::vector<std::string> split_lines(const std::string& text) {
    std::vector<std::string> lines;
    std::size_t start = 0;
    for (std::size_t i = 0; i <= text.size(); ++i) {
        if (i == text.size() || text[i] == '\n') {
            std::size_t end = i;
            if (end > start && i < text.size() && text[end - 1] == '\r') --end;
            lines.push_back(text.substr(start, end - start));
            start = i + 1;
        }
    }
    return lines;
}

std::string join_words(const std::vector<std::string>& parts, const std::string& separator) {
    std::string out;
    for (std::size_t i = 0; i < parts.size(); ++i) out += (i ? separator : "") + parts[i];
    return out;
}

Json or_null(const Json* value) { return js::nullish(value) ? Json(nullptr) : *value; }

} // namespace revisor::worker::detail
