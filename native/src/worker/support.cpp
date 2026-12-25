// Domain: review-plan
// @spec SPEC-NATIVE-NODE-VALUES
#include "worker/support.hpp"

#include "common/js_json.hpp"
#include "common/js_ops.hpp"
#include "common/js_string.hpp"
#include "common/js_value.hpp"
#include "common/node_path.hpp"
#include "lapilli/fs.hpp"

#include <algorithm>
#include <cmath>
#include <filesystem>

namespace revisor::worker::detail {

namespace stdfs = std::filesystem;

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

bool file_exists(const std::string& path) {
    std::error_code error;
    return stdfs::exists(lapilli::fs::from_utf8(node_path::resolve({path})), error);
}

std::optional<std::string> read_text(const std::string& path) {
    try {
        return js::decode_utf8_lossy(lapilli::fs::read_file_or_throw(lapilli::fs::from_utf8(node_path::resolve({path})),
                                                                     std::size_t{1} << 31));
    } catch (...) {
        return std::nullopt;
    }
}

std::string lower_ascii(std::string_view text) {
    std::string out(text);
    for (char& c : out)
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + 32);
    return out;
}

/** JS default sort order (UTF-16 code units) for two UTF-8 strings. */
bool utf16_less(const std::string& left, const std::string& right) {
    const auto units = [](char32_t cp) { return cp >= 0x10000 ? 0xD800 + ((cp - 0x10000) >> 10) : cp; };
    const auto a = js::code_points(left);
    const auto b = js::code_points(right);
    const std::size_t n = std::min(a.size(), b.size());
    for (std::size_t i = 0; i < n; ++i) {
        if (a[i] == b[i]) continue;
        const char32_t ua = units(a[i]);
        const char32_t ub = units(b[i]);
        if (ua != ub) return ua < ub;
        // Both supplementary with the same high surrogate: the low surrogates order as the code points.
        return a[i] < b[i];
    }
    return a.size() < b.size();
}

ProcessResult run(const std::string& command, const std::vector<std::string>& args, const std::string& cwd,
                  const EnvList& env, long long timeout_ms, const std::string& stdin_data) {
    ProcessRequest request;
    request.command = command;
    request.args = args;
    request.cwd = cwd;
    request.env = env;
    request.stdin_data = stdin_data;
    request.timeout = std::chrono::milliseconds(timeout_ms);
    return run_process(request);
}

[[noreturn]] void plain_error(const std::string& message) { throw js::ThrownError("Error", message); }

bool is_string(const Json* value) { return value != nullptr && value->is_string(); }

std::string str_or_empty(const Json* value) { return is_string(value) ? value->get<std::string>() : ""; }

/** typeof value === "object" && value !== null (arrays included). */
bool is_object_like(const Json* value) { return value != nullptr && (value->is_object() || value->is_array()); }

/** `{ key: value }` for a value that may be undefined (nullptr: the key is left out). */
void put(Json& object, const std::string& key, const Json* value) {
    if (value != nullptr) object[key] = *value;
}

/** The message of a caught exception, as `error instanceof Error ? error.message : String(error)`. */
std::string message_of(const std::exception& error) { return error.what(); }

/** `String(value).toLowerCase()`. */
std::string lower(const std::string& text) { return js::to_lower_case(text); }

bool contains_value(const Json& array, const Json& value) {
    if (!array.is_array()) return false;
    for (const Json& item : array)
        if (js::strict_equals(&item, &value)) return true;
    return false;
}

/** for (const x of value ?? []) over an array (other iterables are not produced by the callers). */
std::vector<Json> iterate(const Json* value) {
    std::vector<Json> out;
    if (value != nullptr && value->is_array())
        for (const Json& item : *value) out.push_back(item);
    return out;
}

} // namespace revisor::worker::detail
