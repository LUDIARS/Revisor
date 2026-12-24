// Domain: local-pr-lifecycle
#include "cli/cloud_build.hpp"

#include "cli/git.hpp"
#include "common/js_json.hpp"
#include "common/js_ops.hpp"
#include "common/js_regex.hpp"
#include "common/js_string.hpp"
#include "common/js_value.hpp"
#include "common/node_path.hpp"
#include "lapilli/crypto.hpp"
#include "lapilli/fs.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cerrno>
#include <ctime>
#include <limits>
#include <tuple>
#include <filesystem>
#include <set>
#include <system_error>

namespace revisor::cli {
namespace cloud_build {
namespace {

namespace stdfs = std::filesystem;

constexpr const char* kRequestSchema = "revisor.cloud-build.request/1";
constexpr const char* kResultSchema = "revisor.cloud-build.result/1";
constexpr const char* kGuarantee = "executor-reported";
constexpr double kMaxInputBytes = 64.0 * 1024 * 1024;
constexpr double kHourMs = 60.0 * 60 * 1000;
constexpr double kDayMs = 24.0 * 60 * 60 * 1000;

// ---- small predicates (the regular expressions of the Node modules) -----------------------------

bool all_of(std::string_view text, bool (*accept)(char)) {
    for (char c : text)
        if (!accept(c)) return false;
    return true;
}
bool id_char(char c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-';
}
bool word_char(char c) { return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_'; }
bool repo_char(char c) { return word_char(c) || c == '.' || c == '-'; }
bool lower_hex(char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); }
bool arch_char(char c) { return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_'; }
bool digit(char c) { return c >= '0' && c <= '9'; }

/** /^[A-Za-z0-9._-]{1,max}$/ */
bool is_id(std::string_view text, std::size_t max) { return !text.empty() && text.size() <= max && all_of(text, id_char); }
/** /^[0-9a-f]{n}$/ */
bool is_hex(std::string_view text, std::size_t n) { return text.size() == n && all_of(text, lower_hex); }

/** RegExp#test(value) converts its argument with String(value). */
std::string regex_input(const Json* value) { return value == nullptr ? std::string("undefined") : js::to_string(value); }

bool is_string(const Json* value) { return value != nullptr && value->is_string(); }
const std::string& str(const Json* value) { return value->get_ref<const std::string&>(); }

/** Number.isInteger(value) */
bool is_integer(const Json* value) {
    if (value == nullptr || !value->is_number()) return false;
    const double number = value->get<double>();
    return std::isfinite(number) && std::trunc(number) == number;
}
bool is_integer(double number) { return std::isfinite(number) && std::trunc(number) == number; }

double number_of_text(const std::string& text) {
    const Json value(text);
    return js::to_number(&value);
}

std::string ascii_lower(std::string text) {
    for (char& c : text)
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return text;
}

bool ends_with(std::string_view text, std::string_view suffix) {
    return text.size() >= suffix.size() && text.substr(text.size() - suffix.size()) == suffix;
}
bool starts_with(std::string_view text, std::string_view prefix) { return text.substr(0, prefix.size()) == prefix; }

std::vector<std::string> split(std::string_view text, char separator) {
    std::vector<std::string> parts;
    std::size_t start = 0;
    while (true) {
        const std::size_t at = text.find(separator, start);
        parts.emplace_back(text.substr(start, at == std::string_view::npos ? std::string_view::npos : at - start));
        if (at == std::string_view::npos) break;
        start = at + 1;
    }
    return parts;
}

/** JS's default sort order of strings: UTF-16 code units. */
bool utf16_less(const std::string& left, const std::string& right) { return js::to_units(left) < js::to_units(right); }

[[noreturn]] void fail(const std::string& message) { throw CliError(message); }

// ---- time ----------------------------------------------------------------------------------------

double days_from_civil(long long year, int month, int day) {
    year -= month <= 2 ? 1 : 0;
    const long long era = (year >= 0 ? year : year - 399) / 400;
    const long long yoe = year - era * 400;
    const long long doy = (153 * (month + (month > 2 ? -3 : 9)) + 2) / 5 + day - 1;
    const long long doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return static_cast<double>(era * 146097 + doe - 719468);
}

int number_of(std::string_view digits_text) {
    int value = 0;
    for (char c : digits_text) value = value * 10 + (c - '0');
    return value;
}

std::string iso_from_ms(double ms) {
    const double days = std::floor(ms / kDayMs);
    double rest = ms - days * kDayMs;
    long long z = static_cast<long long>(days) + 719468;
    const long long era = (z >= 0 ? z : z - 146096) / 146097;
    const long long doe = z - era * 146097;
    const long long yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    long long year = yoe + era * 400;
    const long long doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const long long mp = (5 * doy + 2) / 153;
    const int day = static_cast<int>(doy - (153 * mp + 2) / 5 + 1);
    const int month = static_cast<int>(mp < 10 ? mp + 3 : mp - 9);
    if (month <= 2) ++year;
    const long long total = static_cast<long long>(rest);
    char buffer[64];
    if (year >= 0 && year <= 9999) {
        std::snprintf(buffer, sizeof buffer, "%04lld-%02d-%02dT%02lld:%02lld:%02lld.%03lldZ", year, month, day, total / 3600000,
                      total / 60000 % 60, total / 1000 % 60, total % 1000);
    } else {
        std::snprintf(buffer, sizeof buffer, "%c%06lld-%02d-%02dT%02lld:%02lld:%02lld.%03lldZ", year < 0 ? '-' : '+',
                      year < 0 ? -year : year, month, day, total / 3600000, total / 60000 % 60, total / 1000 % 60, total % 1000);
    }
    return buffer;
}

double now_ms() {
    return static_cast<double>(
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count());
}

/** The offset of local time from UTC at the local wall-clock time given (mktime's reading). */
std::optional<double> local_to_utc(long long year, int month, int day, int hour, int minute, int second) {
    std::tm local{};
    local.tm_year = static_cast<int>(year - 1900);
    local.tm_mon = month - 1;
    local.tm_mday = day;
    local.tm_hour = hour;
    local.tm_min = minute;
    local.tm_sec = second;
    local.tm_isdst = -1;
    const std::time_t seconds = std::mktime(&local);
    if (seconds == static_cast<std::time_t>(-1)) return std::nullopt;
    return static_cast<double>(seconds) * 1000;
}

} // namespace

std::optional<double> parse_iso_time(std::string_view text) {
    std::size_t at = 0;
    long long year = 0;
    if (!text.empty() && (text[0] == '+' || text[0] == '-')) {
        if (text.size() < 7 || !all_of(text.substr(1, 6), digit)) return std::nullopt;
        year = number_of(text.substr(1, 6));
        if (text[0] == '-') {
            if (year == 0) return std::nullopt;  // -000000 is not a year
            year = -year;
        }
        at = 7;
    } else {
        if (text.size() < 4 || !all_of(text.substr(0, 4), digit)) return std::nullopt;
        year = number_of(text.substr(0, 4));
        at = 4;
    }
    int month = 1;
    int day = 1;
    if (at < text.size() && text[at] == '-') {
        if (at + 3 > text.size() || !all_of(text.substr(at + 1, 2), digit)) return std::nullopt;
        month = number_of(text.substr(at + 1, 2));
        at += 3;
        if (at < text.size() && text[at] == '-') {
            if (at + 3 > text.size() || !all_of(text.substr(at + 1, 2), digit)) return std::nullopt;
            day = number_of(text.substr(at + 1, 2));
            at += 3;
        }
    }
    if (month < 1 || month > 12 || day < 1 || day > 31) return std::nullopt;
    const double date_ms = days_from_civil(year, month, day) * kDayMs;
    if (at == text.size()) return date_ms;  // a date alone is UTC
    if (text[at] != 'T' || at + 6 > text.size() || text[at + 3] != ':' || !all_of(text.substr(at + 1, 2), digit)
        || !all_of(text.substr(at + 4, 2), digit)) {
        return std::nullopt;
    }
    const int hour = number_of(text.substr(at + 1, 2));
    const int minute = number_of(text.substr(at + 4, 2));
    at += 6;
    int second = 0;
    double millis = 0;
    if (at < text.size() && text[at] == ':') {
        if (at + 3 > text.size() || !all_of(text.substr(at + 1, 2), digit)) return std::nullopt;
        second = number_of(text.substr(at + 1, 2));
        at += 3;
        if (at < text.size() && text[at] == '.') {
            std::size_t end = at + 1;
            while (end < text.size() && digit(text[end])) ++end;
            if (end == at + 1) return std::nullopt;
            const std::string fraction(text.substr(at + 1, std::min<std::size_t>(3, end - at - 1)));
            millis = number_of(fraction) * std::pow(10.0, 3 - static_cast<double>(fraction.size()));
            at = end;
        }
    }
    if (minute > 59 || second > 59 || hour > 24 || (hour == 24 && (minute != 0 || second != 0 || millis != 0))) {
        return std::nullopt;
    }
    const double clock_ms = ((hour * 60.0 + minute) * 60 + second) * 1000 + millis;
    if (at == text.size()) {
        // A date-time with no zone is local time in JavaScript.
        const auto midnight = local_to_utc(year, month, day, 0, 0, 0);
        if (!midnight) return std::nullopt;
        const auto local = local_to_utc(year, month, day, hour, minute, second);
        if (!local) return std::nullopt;
        return *local + millis;
    }
    double offset = 0;
    if (text[at] == 'Z' && at + 1 == text.size()) {
        offset = 0;
    } else if ((text[at] == '+' || text[at] == '-') && at + 6 == text.size() && text[at + 3] == ':'
               && all_of(text.substr(at + 1, 2), digit) && all_of(text.substr(at + 4, 2), digit)) {
        const int hours = number_of(text.substr(at + 1, 2));
        const int minutes = number_of(text.substr(at + 4, 2));
        if (hours > 23 || minutes > 59) return std::nullopt;
        offset = (hours * 60.0 + minutes) * 60'000 * (text[at] == '+' ? 1 : -1);
    } else {
        return std::nullopt;
    }
    const double ms = date_ms + clock_ms - offset;
    if (std::fabs(ms) > 8.64e15) return std::nullopt;
    return ms;
}

std::string canonical_json(const Json& value) {
    if (value.is_array()) {
        std::string out = "[";
        bool first = true;
        for (const Json& item : value) {
            if (!first) out += ",";
            first = false;
            out += canonical_json(item);
        }
        return out + "]";
    }
    if (value.is_object()) {
        std::vector<std::string> keys;
        for (auto it = value.begin(); it != value.end(); ++it) keys.push_back(it.key());
        std::sort(keys.begin(), keys.end(), utf16_less);
        std::string out = "{";
        bool first = true;
        for (const std::string& key : keys) {
            if (!first) out += ",";
            first = false;
            out += lapilli::json::stringify(Json(key)) + ":" + canonical_json(value.at(key));
        }
        return out + "}";
    }
    return lapilli::json::stringify(value);
}

std::string digest_of(const Json& value) { return lapilli::crypto::sha256_hex(canonical_json(value)); }

namespace {

// ---- input-policy.mjs ---------------------------------------------------------------------------

bool looks_secret(const std::string& path) {
    const std::string lower = ascii_lower(path);
    const std::vector<std::string> segments = split(lower, '/');
    const std::string& last = segments.back();
    for (std::size_t i = 0; i < segments.size(); ++i) {
        // (^|\/)\.env($|\.)
        if (segments[i] == ".env" && i + 1 == segments.size()) return true;
        if (starts_with(segments[i], ".env.")) return true;
    }
    for (const char* suffix : {".pem", ".key", ".pfx", ".p12", ".db"})
        if (ends_with(lower, suffix)) return true;
    if (starts_with(last, "credentials")) return true;
    for (const char* prefix : {"id_rsa", "id_ed25519", "id_ecdsa"})
        if (starts_with(last, prefix)) return true;
    return last.find(".sqlite") != std::string::npos;
}

std::string normalize_input_path(const Json* value) {
    if (!is_string(value) || js::trim(str(value)).empty()) fail("input path must be a non-empty string.");
    const std::string& raw = str(value);
    std::string path = js::trim(raw);
    std::replace(path.begin(), path.end(), '\\', '/');
    const bool drive = path.size() >= 2 && path[1] == ':'
                       && ((path[0] >= 'a' && path[0] <= 'z') || (path[0] >= 'A' && path[0] <= 'Z'));
    if (starts_with(path, "/") || drive) fail("input '" + raw + "' must be relative to the repository.");
    const std::vector<std::string> segments = split(path, '/');
    for (const std::string& segment : segments) {
        if (segment == ".." || segment == "." || segment.empty()) {
            fail("input '" + raw + "' must not contain empty, '.' or '..' segments.");
        }
    }
    if (segments[0] == ".git") fail("input '" + raw + "' is inside .git.");
    if (looks_secret(path)) fail("input '" + raw + "' looks like a secret or database and is not transferred.");
    return path;
}

void assert_input_size(const std::string& path, const Json* size) {
    if (!is_integer(size) || size->get<double>() < 0) fail("input '" + path + "' has an invalid size.");
    if (size->get<double>() > kMaxInputBytes) fail("input '" + path + "' exceeds 67108864 bytes.");
}

// ---- environment.mjs ----------------------------------------------------------------------------

Json parse_environment(const Json* value, const std::string& label) {
    if (value == nullptr || !js::truthy(value) || !(value->is_object() || value->is_array())) {
        fail(label + " must be an object.");
    }
    const Json* os = js::get(value, "os");
    if (!(js::equals(os, "windows") || js::equals(os, "linux") || js::equals(os, "macos"))) {
        fail(label + ".os must be one of windows, linux, macos.");
    }
    const Json* arch = js::get(value, "arch");
    if (!is_string(arch) || str(arch).size() < 2 || str(arch).size() > 16 || !all_of(str(arch), arch_char)) {
        fail(label + ".arch is invalid.");
    }
    const Json* toolchain = js::get(value, "toolchain");
    const Json* name = js::truthy(toolchain) ? js::get(toolchain, "name") : nullptr;
    const Json* version = js::truthy(toolchain) ? js::get(toolchain, "version") : nullptr;
    if (!js::truthy(toolchain) || !is_string(name) || js::trim(str(name)).empty() || !is_string(version)
        || js::trim(str(version)).empty()) {
        fail(label + ".toolchain needs name and version.");
    }
    const Json* cmake = js::get(value, "cmake");
    if (cmake != nullptr && (!is_string(cmake) || js::trim(str(cmake)).empty())) fail(label + ".cmake must be a non-empty string.");
    Json out = Json::object();
    out["os"] = *os;
    out["arch"] = *arch;
    out["toolchain"] = Json::object();
    out["toolchain"]["name"] = js::trim(str(name));
    out["toolchain"]["version"] = js::trim(str(version));
    if (cmake != nullptr) out["cmake"] = js::trim(str(cmake));
    return out;
}

std::string text_or_undefined(const Json* value) { return is_string(value) ? str(value) : std::string("\x01undefined"); }

std::vector<std::string> environment_mismatches(const Json& required, const Json& actual) {
    std::vector<std::string> mismatches;
    const auto field = [](const Json& object, std::string_view a, std::string_view b = {}) -> const Json* {
        const Json* value = js::get(&object, a);
        return b.empty() ? value : (value == nullptr ? nullptr : js::get(value, b));
    };
    if (!js::strict_equals(field(required, "os"), field(actual, "os"))) mismatches.push_back("os");
    if (!js::strict_equals(field(required, "arch"), field(actual, "arch"))) mismatches.push_back("arch");
    const Json* required_name = field(required, "toolchain", "name");
    const Json* actual_name = field(actual, "toolchain", "name");
    if (!is_string(required_name) || !is_string(actual_name)
        || js::to_lower_case(str(required_name)) != js::to_lower_case(str(actual_name))) {
        mismatches.push_back("toolchain.name");
    }
    if (!js::strict_equals(field(required, "toolchain", "version"), field(actual, "toolchain", "version"))) {
        mismatches.push_back("toolchain.version");
    }
    const Json* required_cmake = field(required, "cmake");
    if (required_cmake != nullptr && !js::strict_equals(required_cmake, field(actual, "cmake"))) mismatches.push_back("cmake");
    return mismatches;
}

// ---- result-shape.mjs ---------------------------------------------------------------------------

bool is_status(const Json* value) {
    return js::equals(value, "passed") || js::equals(value, "failed") || js::equals(value, "not_executed");
}

Json non_negative_integer(const Json* value, const std::string& label) {
    if (!is_integer(value) || value->get<double>() < 0) fail(label + " must be a non-negative integer.");
    return *value;
}

Json iso_time(const Json* value, const std::string& label) {
    if (!is_string(value) || !parse_iso_time(str(value))) fail(label + " must be an ISO time.");
    return *value;
}

Json parse_test_result(const Json& value, std::size_t index) {
    const std::string prefix = "tests[" + std::to_string(index) + "]";
    const Json* name = js::truthy(&value) ? js::get(&value, "name") : nullptr;
    if (!js::truthy(&value) || !is_string(name) || js::trim(str(name)).empty()) fail(prefix + ".name is required.");
    const Json* status = js::get(&value, "status");
    if (!is_status(status)) fail(prefix + ".status is invalid.");
    const Json* exit_code = js::get(&value, "exitCode");
    if (exit_code != nullptr && !is_integer(exit_code)) fail(prefix + ".exitCode must be an integer.");
    Json out = Json::object();
    out["name"] = js::trim(str(name));
    out["status"] = *status;
    if (exit_code != nullptr) out["exitCode"] = *exit_code;
    const Json* duration = js::get(&value, "durationMs");
    if (duration != nullptr) out["durationMs"] = non_negative_integer(duration, prefix + ".durationMs");
    return out;
}

Json parse_result(const Json& value) {
    if (!js::truthy(&value) || !(value.is_object() || value.is_array())) fail("result must be an object.");
    if (!js::equals(js::get(&value, "schema"), kResultSchema)) fail(std::string("result.schema must be ") + kResultSchema + ".");
    for (const char* key : {"requestId", "shardId", "headSha", "requestDigest", "nonce"}) {
        const Json* field = js::get(&value, key);
        if (!is_string(field) || str(field).empty()) fail(std::string("result.") + key + " is required.");
    }
    const Json* status = js::get(&value, "status");
    if (!is_status(status)) fail("result.status must be passed, failed or not_executed.");
    const Json* exit_code = js::get(&value, "exitCode");
    if (!js::equals(status, "not_executed") && !is_integer(exit_code)) {
        fail("result.exitCode is required unless the shard was not executed.");
    }
    if (exit_code != nullptr && !exit_code->is_null() && !is_integer(exit_code)) fail("result.exitCode must be an integer.");
    const Json* tests = js::get(&value, "tests");
    if (!js::is_array(tests)) fail("result.tests must be an array.");
    const Json* log = js::get(&value, "log");
    const Json* log_file = js::truthy(log) ? js::get(log, "file") : nullptr;
    const Json* log_sha = js::truthy(log) ? js::get(log, "sha256") : nullptr;
    if (!js::truthy(log) || !is_string(log_file) || !is_id(str(log_file), 120)
        || !is_hex(js::nullish(log_sha) ? std::string() : regex_input(log_sha), 64)) {
        fail("result.log needs a plain file name and sha256.");
    }
    Json out = Json::object();
    for (const char* key : {"schema", "requestId", "shardId", "headSha", "requestDigest", "nonce", "status"})
        out[key] = *js::get(&value, key);
    out["exitCode"] = is_integer(exit_code) ? *exit_code : Json(nullptr);
    out["durationMs"] = non_negative_integer(js::get(&value, "durationMs"), "result.durationMs");
    out["startedAt"] = iso_time(js::get(&value, "startedAt"), "result.startedAt");
    out["finishedAt"] = iso_time(js::get(&value, "finishedAt"), "result.finishedAt");
    out["environment"] = parse_environment(js::get(&value, "environment"), "result.environment");
    Json parsed_tests = Json::array();
    std::size_t index = 0;
    for (const Json& test : *tests) parsed_tests.push_back(parse_test_result(test, index++));
    out["tests"] = parsed_tests;
    Json parsed_log = Json::object();
    parsed_log["file"] = *log_file;
    parsed_log["sha256"] = *log_sha;
    parsed_log["size"] = non_negative_integer(js::get(log, "size"), "result.log.size");
    out["log"] = parsed_log;
    return out;
}

// ---- classify.mjs -------------------------------------------------------------------------------

bool accepted_classification(const Json* value) {
    return js::equals(value, "passed") || js::equals(value, "failed") || js::equals(value, "not_executed");
}

Json rejected(const std::string& reason, const std::string& detail = {}) {
    Json out = Json::object();
    out["classification"] = "rejected";
    out["reason"] = reason;
    if (!detail.empty()) out["detail"] = detail;
    return out;
}

double date_parse(const Json* value) {
    if (!is_string(value)) return std::numeric_limits<double>::quiet_NaN();
    const auto parsed = parse_iso_time(str(value));
    return parsed ? *parsed : std::numeric_limits<double>::quiet_NaN();
}

std::vector<std::string> sorted_names(const Json* list) {
    std::vector<std::string> names;
    if (list != nullptr && list->is_array())
        for (const Json& item : *list) names.push_back(regex_input(&item));
    std::stable_sort(names.begin(), names.end(), utf16_less);
    return names;
}

Json outcome_of(const Json& result) {
    Json out = Json::object();
    if (js::equals(js::get(&result, "status"), "not_executed")) {
        out["classification"] = "not_executed";
        return out;
    }
    bool any_failed = false;
    for (const Json& test : result.at("tests")) {
        if (!js::equals(js::get(&test, "status"), "passed")) any_failed = true;
        const Json* exit_code = js::get(&test, "exitCode");
        if (exit_code != nullptr && exit_code->get<double>() != 0) any_failed = true;
    }
    const Json& exit_code = result.at("exitCode");
    if (!exit_code.is_number() || exit_code.get<double>() != 0) any_failed = true;
    const bool passed = js::equals(js::get(&result, "status"), "passed");
    if (passed && any_failed) return rejected("inconsistent_status", "status passed with a failing test or non-zero exit");
    out["classification"] = passed ? "passed" : "failed";
    return out;
}

Json classify_result(const Json& raw, const Json* request, const std::optional<std::string>& log_bytes,
                     const std::vector<const Json*>& prior) {
    Json result;
    try {
        result = parse_result(raw);
    } catch (const CliError& error) {
        Json out = Json::object();
        out["classification"] = "invalid";
        out["reason"] = "invalid_shape";
        out["detail"] = error.what();
        return out;
    }
    const std::string result_digest = digest_of(result);
    Json base = Json::object();
    base["requestId"] = result["requestId"];
    base["shardId"] = result["shardId"];
    base["headSha"] = result["headSha"];
    base["resultDigest"] = result_digest;
    base["guarantee"] = kGuarantee;
    const auto decide = [&](const Json& verdict) {
        Json out = base;
        js::spread_into(out, verdict);
        return out;
    };
    if (request == nullptr) return decide(rejected("unknown_request"));
    if (str(&result["requestDigest"]) != digest_of(*request)) return decide(rejected("request_digest_mismatch"));
    if (!js::strict_equals(&result["nonce"], js::get(request, "nonce"))
        || !js::strict_equals(&result["shardId"], js::get(request, "shardId"))) {
        return decide(rejected("nonce_mismatch"));
    }
    if (!js::strict_equals(&result["headSha"], js::get(request, "headSha"))) return decide(rejected("head_mismatch"));
    const Json* required_environment = js::get(request, "environment");
    const std::vector<std::string> mismatches =
        environment_mismatches(required_environment == nullptr ? Json::object() : *required_environment, result["environment"]);
    if (!mismatches.empty()) {
        std::string detail;
        for (std::size_t i = 0; i < mismatches.size(); ++i) detail += (i ? "," : "") + mismatches[i];
        return decide(rejected("environment_mismatch", detail));
    }
    if (!log_bytes) return decide(rejected("log_missing"));
    const std::string log_sha256 = lapilli::crypto::sha256_hex(*log_bytes);
    const Json log_sha_json(log_sha256);
    if (!js::strict_equals(&result["log"]["sha256"], &log_sha_json) || static_cast<double>(log_bytes->size()) != result["log"]["size"].get<double>()) {
        return decide(rejected("log_hash_mismatch"));
    }
    const double finished = date_parse(&result["finishedAt"]);
    if (finished > date_parse(js::get(request, "expiresAt")) || finished < date_parse(js::get(request, "issuedAt"))
        || date_parse(&result["startedAt"]) > finished) {
        return decide(rejected("stale"));
    }
    Json result_names = Json::array();
    for (const Json& test : result["tests"]) result_names.push_back(test["name"]);
    if (sorted_names(&result_names) != sorted_names(js::get(request, "tests"))
        || !js::is_array(js::get(request, "tests"))) {
        return decide(rejected("test_set_mismatch"));
    }
    for (const Json* record : prior) {
        if (!accepted_classification(js::get(record, "classification"))) continue;
        Json verdict = Json::object();
        if (js::equals(js::get(record, "resultDigest"), result_digest) && js::equals(js::get(record, "logSha256"), log_sha256)) {
            verdict["classification"] = "duplicate";
            verdict["reason"] = "identical";
            return decide(verdict);
        }
        return decide(rejected("conflicting_duplicate"));
    }
    Json verdict = outcome_of(result);
    if (const Json* run_id = js::get(request, "runId")) verdict["runId"] = *run_id;
    verdict["status"] = result["status"];
    verdict["exitCode"] = result["exitCode"];
    verdict["durationMs"] = result["durationMs"];
    verdict["logSha256"] = log_sha256;
    verdict["environment"] = result["environment"];
    return decide(verdict);
}

// ---- exchange-files.mjs and ledger.mjs ----------------------------------------------------------

bool is_directory(const std::string& path) {
    std::error_code code;
    return stdfs::is_directory(lapilli::fs::from_utf8(path), code);
}

void mkdir_recursive(const std::string& path) {
    std::error_code code;
    stdfs::create_directories(lapilli::fs::from_utf8(path), code);
    if (code && !is_directory(path)) {
        fail(code == std::errc::file_exists || code == std::errc::not_a_directory ? "EEXIST: file already exists, mkdir '" + path + "'"
                                                                                  : "EACCES: permission denied, mkdir '" + path + "'");
    }
}

std::string read_bytes(const std::string& path) {
    if (is_directory(path)) fail("EISDIR: illegal operation on a directory, read");
    const auto result = lapilli::fs::read_file(lapilli::fs::from_utf8(path), std::size_t{1} << 31);
    if (result.status == lapilli::fs::ReadStatus::ok) return result.bytes;
    if (result.status == lapilli::fs::ReadStatus::missing) fail("ENOENT: no such file or directory, open '" + path + "'");
    fail("EACCES: permission denied, open '" + path + "'");
}

void write_bytes(const std::string& path, std::string_view bytes) {
    if (is_directory(path)) fail("EISDIR: illegal operation on a directory, open '" + path + "'");
    if (!is_directory(node_path::dirname(path))) fail("ENOENT: no such file or directory, open '" + path + "'");
    try {
        lapilli::fs::write_file(lapilli::fs::from_utf8(path), bytes, false);
    } catch (const std::exception&) {
        fail("EACCES: permission denied, open '" + path + "'");
    }
}

/** readdirSync(dir): names in the order libuv's scandir gives them (sorted by bytes). */
std::vector<std::string> read_dir(const std::string& path) {
    std::error_code code;
    std::vector<std::string> names;
    stdfs::directory_iterator it(lapilli::fs::from_utf8(path), code);
    if (code) fail("ENOENT: no such file or directory, scandir '" + path + "'");
    for (const auto& entry : it) names.push_back(lapilli::fs::to_utf8(entry.path().filename()));
    std::sort(names.begin(), names.end());
    return names;
}

std::string safe_id(const std::string& request_id) {
    if (!is_id(request_id, 120)) fail("request id is not a safe file name.");
    return request_id;
}

struct ManifestEntry {
    std::string path;
    double size = 0;
    std::string sha256;
    std::string git_blob;
    std::string absolute;
};

std::string write_outbox(const std::string& exchange, const Json& request, const std::vector<ManifestEntry>& inputs) {
    const std::string id = safe_id(str(&request["requestId"]));
    const std::string outbox = node_path::join({exchange, "outbox", id});
    if (exists(node_path::join({exchange, "requests", id + ".json"}))) fail("request " + id + " already exists.");
    for (const ManifestEntry& input : inputs) {
        std::vector<std::string> parts{outbox, "inputs"};
        for (const std::string& segment : split(input.path, '/')) parts.push_back(segment);
        const std::string target = node_path::join(parts);
        mkdir_recursive(node_path::join({target, ".."}));
        write_bytes(target, read_bytes(input.absolute));
    }
    const std::string text = lapilli::json::stringify(request, 2) + "\n";
    write_bytes(node_path::join({outbox, "request.json"}), text);
    mkdir_recursive(node_path::join({exchange, "requests"}));
    write_bytes(node_path::join({exchange, "requests", id + ".json"}), text);
    return outbox;
}

std::optional<Json> load_request(const std::string& exchange, const std::string& request_id) {
    if (!is_id(request_id, 120)) return std::nullopt;
    const std::string path = node_path::join({exchange, "requests", request_id + ".json"});
    if (!exists(path)) return std::nullopt;
    return parse_js_json(read_text_file(path));
}

std::vector<Json> load_all_requests(const std::string& exchange) {
    const std::string dir = node_path::join({exchange, "requests"});
    std::vector<Json> requests;
    if (!exists(dir)) return requests;
    for (const std::string& name : read_dir(dir)) {
        if (!ends_with(name, ".json")) continue;
        requests.push_back(parse_js_json(read_text_file(node_path::join({dir, name}))));
    }
    return requests;
}

struct Received {
    Json raw;
    std::optional<std::string> log_bytes;
    std::optional<std::string> log_name;
};

Received read_result_dir(const std::string& result_dir) {
    Received received;
    received.raw = parse_js_json(read_text_file(node_path::join({result_dir, "result.json"})));
    const Json* log = (received.raw.is_object() || received.raw.is_array()) ? js::get(&received.raw, "log") : nullptr;
    const Json* name = log != nullptr && (log->is_object() || log->is_array()) ? js::get(log, "file") : nullptr;
    if (is_string(name) && is_id(str(name), 120)) {
        received.log_name = str(name);
        const std::string log_path = node_path::join({result_dir, str(name)});
        if (exists(log_path)) received.log_bytes = read_bytes(log_path);
    }
    return received;
}

std::string archive_result(const std::string& exchange, const std::optional<std::string>& request_id, const Received& received) {
    const std::string base =
        node_path::join({exchange, "results", request_id && is_id(*request_id, 120) ? *request_id : std::string("_unknown")});
    mkdir_recursive(base);
    const std::string slot = node_path::join({base, std::to_string(read_dir(base).size() + 1)});
    std::error_code code;
    if (!stdfs::create_directory(lapilli::fs::from_utf8(slot), code) || code) fail("EEXIST: file already exists, mkdir '" + slot + "'");
    write_bytes(node_path::join({slot, "result.json"}), lapilli::json::stringify(received.raw, 2) + "\n");
    if (received.log_bytes && received.log_name) write_bytes(node_path::join({slot, *received.log_name}), *received.log_bytes);
    return slot;
}

std::vector<Json> read_ledger(const std::string& exchange) {
    const std::string path = node_path::join({exchange, "ledger.jsonl"});
    std::vector<Json> records;
    if (!exists(path)) return records;
    std::size_t index = 0;
    for (const std::string& line : split(read_text_file(path), '\n')) {
        if (js::trim(line).empty()) continue;
        ++index;
        try {
            records.push_back(parse_js_json(line));
        } catch (const std::exception&) {
            fail("ledger line " + std::to_string(index) + " is not valid JSON.");
        }
    }
    return records;
}

void append_ledger(const std::string& exchange, const Json& record) {
    const std::string path = node_path::join({exchange, "ledger.jsonl"});
    mkdir_recursive(node_path::dirname(path));
    try {
        lapilli::fs::append_file(lapilli::fs::from_utf8(path), lapilli::json::stringify(record) + "\n", false);
    } catch (const std::exception&) {
        fail("EACCES: permission denied, open '" + path + "'");
    }
}

double shard_index(const Json& request) {
    const Json* shard = js::get(&request, "shard");
    return shard == nullptr ? std::numeric_limits<double>::quiet_NaN() : js::to_number(js::get(shard, "index"));
}

Json summarize_run(const std::vector<Json>& records, const std::vector<Json>& requests, const std::string& run_id,
                   const std::string& head_sha) {
    std::vector<const Json*> shards;
    for (const Json& request : requests)
        if (js::equals(js::get(&request, "runId"), run_id) && js::equals(js::get(&request, "headSha"), head_sha)) {
            shards.push_back(&request);
        }
    Json out = Json::object();
    out["runId"] = run_id;
    out["headSha"] = head_sha;
    if (shards.empty()) {
        out["state"] = "unknown";
        out["shards"] = Json::array();
        return out;
    }
    std::stable_sort(shards.begin(), shards.end(), [](const Json* left, const Json* right) {
        const double difference = shard_index(*left) - shard_index(*right);
        return difference < 0;  // NaN compares as equal
    });
    Json rows = Json::array();
    std::vector<std::string> outcomes;
    for (const Json* request : shards) {
        std::string outcome = "missing";
        for (const Json& record : records) {
            if (js::strict_equals(js::get(&record, "requestId"), js::get(request, "requestId"))
                && accepted_classification(js::get(&record, "classification"))) {
                outcome = str(js::get(&record, "classification"));
                break;
            }
        }
        Json row = Json::object();
        if (const Json* shard_id = js::get(request, "shardId")) row["shardId"] = *shard_id;
        if (const Json* request_id = js::get(request, "requestId")) row["requestId"] = *request_id;
        row["outcome"] = outcome;
        rows.push_back(row);
        outcomes.push_back(outcome);
    }
    const Json* first_shard = js::get(shards[0], "shard");
    const Json* expected = first_shard == nullptr ? nullptr : js::get(first_shard, "count");
    std::string state = "complete";
    if (std::find(outcomes.begin(), outcomes.end(), "failed") != outcomes.end()) {
        state = "failed";
    } else if (static_cast<double>(rows.size()) < js::to_number(expected)
               || std::any_of(outcomes.begin(), outcomes.end(), [](const std::string& o) { return o != "passed"; })) {
        state = "partial";
    }
    out["state"] = state;
    if (expected != nullptr) out["expectedShards"] = *expected;
    out["shards"] = rows;
    return out;
}

// ---- input-manifest.mjs and request.mjs ---------------------------------------------------------

std::string git_output(const std::string& repo, const Args& args) {
    const GitRun run = run_git(repo, args, std::chrono::seconds(60));
    if (!run.ok) fail("git " + args[0] + " failed: " + js::slice_units(js::trim(run.stderr_text), 300));
    return js::trim(run.stdout_text);
}

std::vector<ManifestEntry> build_input_manifest(const std::string& repo, const std::string& head_sha,
                                                const std::vector<std::string>& paths) {
    std::vector<ManifestEntry> manifest;
    for (const std::string& raw : paths) {
        const Json raw_json(raw);
        ManifestEntry entry;
        entry.path = normalize_input_path(&raw_json);
        std::vector<std::string> parts{repo};
        for (const std::string& segment : split(entry.path, '/')) parts.push_back(segment);
        entry.absolute = node_path::join(parts);
        std::error_code code;
        const auto native = lapilli::fs::from_utf8(entry.absolute);
        const auto status = stdfs::status(native, code);
        if (code || !stdfs::exists(status)) fail("ENOENT: no such file or directory, stat '" + entry.absolute + "'");
        entry.size = stdfs::is_directory(status) ? 4096 : static_cast<double>(stdfs::file_size(native, code));
        const Json size = js::number(entry.size);
        assert_input_size(entry.path, &size);
        const std::string head_blob = git_output(repo, {"rev-parse", "--verify", head_sha + ":" + entry.path});
        const std::string worktree_blob = git_output(repo, {"hash-object", "--", entry.path});
        if (head_blob != worktree_blob) {
            fail("input '" + entry.path + "' in the working tree differs from " + head_sha.substr(0, 12)
                 + "; check out the head first.");
        }
        entry.sha256 = lapilli::crypto::sha256_hex(read_bytes(entry.absolute));
        entry.git_blob = head_blob;
        manifest.push_back(std::move(entry));
    }
    return manifest;
}

std::string require_id(const std::string& value, const std::string& label) {
    if (!is_id(value, 80)) fail(label + " must match /^[A-Za-z0-9._-]{1,80}$/.");
    return value;
}

bool is_repository(const std::string& value) {
    const std::size_t slash = value.find('/');
    if (slash == std::string::npos || slash == 0 || slash + 1 == value.size()) return false;
    return all_of(std::string_view(value).substr(0, slash), repo_char)
           && all_of(std::string_view(value).substr(slash + 1), repo_char);
}

struct RequestParams {
    std::string pull_request_id;
    double pull_request_number = 0;
    std::string repository;
    std::string head_sha;
    std::string run_id;
    double shard_index = 0;
    double shard_count = 0;
    std::vector<std::string> tests;
    Json environment;
    std::vector<ManifestEntry> inputs;
    std::optional<double> ttl_hours;
};

Json parse_tests(const std::vector<std::string>& tests) {
    if (tests.empty()) fail("at least one test is required.");
    Json names = Json::array();
    std::set<std::string> seen;
    for (const std::string& name : tests) {
        if (js::trim(name).empty()) fail("test names must be non-empty strings.");
        names.push_back(js::trim(name));
        seen.insert(js::trim(name));
    }
    if (seen.size() != names.size()) fail("test names must be unique.");
    return names;
}

Json parse_inputs(const std::vector<ManifestEntry>& inputs) {
    if (inputs.empty()) fail("at least one input file is required.");
    std::vector<Json> parsed;
    for (const ManifestEntry& input : inputs) {
        const Json raw_path(input.path);
        const std::string path = normalize_input_path(&raw_path);
        const Json size = js::number(input.size);
        assert_input_size(path, &size);
        if (!is_hex(input.sha256, 64)) fail("input '" + path + "' needs a sha256.");
        if (!is_hex(input.git_blob, 40) && !is_hex(input.git_blob, 64)) fail("input '" + path + "' needs a git blob id.");
        Json entry = Json::object();
        entry["path"] = path;
        entry["size"] = size;
        entry["sha256"] = input.sha256;
        entry["gitBlob"] = input.git_blob;
        parsed.push_back(entry);
    }
    std::stable_sort(parsed.begin(), parsed.end(), [](const Json& left, const Json& right) {
        return utf16_less(str(&left["path"]), str(&right["path"]));
    });
    for (std::size_t i = 1; i < parsed.size(); ++i) {
        if (parsed[i]["path"] == parsed[i - 1]["path"]) fail("input '" + str(&parsed[i]["path"]) + "' is listed twice.");
    }
    Json out = Json::array();
    for (Json& entry : parsed) out.push_back(std::move(entry));
    return out;
}

Json build_request(const RequestParams& params, double now) {
    const std::string pull_request_id = require_id(params.pull_request_id, "pull request id");
    if (!is_integer(params.pull_request_number) || params.pull_request_number < 1) {
        fail("pull request number must be a positive integer.");
    }
    if (!is_repository(params.repository)) fail("repository must be owner/name.");
    if (!is_hex(params.head_sha, 40)) fail("head must be a 40-digit lowercase hex sha.");
    const std::string run_id = require_id(params.run_id, "run id");
    if (!is_integer(params.shard_count) || params.shard_count < 1 || params.shard_count > 1000) {
        fail("shard count must be 1..1000.");
    }
    if (!is_integer(params.shard_index) || params.shard_index < 0 || params.shard_index >= params.shard_count) {
        fail("shard index must be 0..count-1.");
    }
    const std::string shard_id = js::number_to_string(params.shard_index + 1) + "of" + js::number_to_string(params.shard_count);
    const double ttl_hours = params.ttl_hours.value_or(24);
    if (!std::isfinite(ttl_hours) || ttl_hours <= 0 || ttl_hours > 24 * 14) fail("ttl hours must be within 0..336.");
    Json request = Json::object();
    request["schema"] = kRequestSchema;
    std::string request_id =
        pull_request_id.substr(0, 12) + "-" + params.head_sha.substr(0, 12) + "-" + run_id + "-" + shard_id;
    request["requestId"] = request_id.substr(0, 120);
    request["pullRequest"] = Json::object();
    request["pullRequest"]["id"] = pull_request_id;
    request["pullRequest"]["number"] = js::number(params.pull_request_number);
    request["pullRequest"]["repository"] = params.repository;
    request["headSha"] = params.head_sha;
    request["runId"] = run_id;
    request["shardId"] = shard_id;
    request["shard"] = Json::object();
    request["shard"]["index"] = js::number(params.shard_index);
    request["shard"]["count"] = js::number(params.shard_count);
    request["tests"] = parse_tests(params.tests);
    request["environment"] = parse_environment(&params.environment, "environment");
    request["inputs"] = parse_inputs(params.inputs);
    std::string nonce;
    for (unsigned char byte : lapilli::crypto::random_bytes(16)) {
        static const char* const kHex = "0123456789abcdef";
        nonce += kHex[byte >> 4];
        nonce += kHex[byte & 15];
    }
    request["nonce"] = nonce;
    request["issuedAt"] = iso_from_ms(now);
    request["expiresAt"] = iso_from_ms(std::trunc(now + ttl_hours * kHourMs));
    return request;
}

// ---- command.mjs --------------------------------------------------------------------------------

std::string required(const Args& args, const std::string& name) {
    const auto value = option(args, name);
    if (!value) fail(name + " is required.");
    return *value;
}

std::vector<std::string> repeated(const Args& args, const std::string& name) {
    std::vector<std::string> values;
    for (std::size_t i = 0; i < args.size(); ++i) {
        if (args[i] != name) continue;
        if (i + 1 >= args.size() || starts_with(args[i + 1], "--")) fail(name + " needs a value.");
        values.push_back(args[i + 1]);
    }
    return values;
}

std::pair<double, double> parse_shard_option(const std::string& value) {
    const std::size_t slash = value.find('/');
    const auto digits_only = [](std::string_view text) { return !text.empty() && all_of(text, digit); };
    if (slash == std::string::npos || !digits_only(std::string_view(value).substr(0, slash))
        || !digits_only(std::string_view(value).substr(slash + 1))) {
        fail("--shard must be <index>/<count> (index starts at 0).");
    }
    return {number_of_text(value.substr(0, slash)), number_of_text(value.substr(slash + 1))};
}

Json parse_toolchain(const std::string& value) {
    const std::size_t at = value.rfind('@');
    if (at == std::string::npos || at == 0 || at == value.size() - 1) fail("--toolchain must be <name>@<version>.");
    Json out = Json::object();
    out["name"] = value.substr(0, at);
    out["version"] = value.substr(at + 1);
    return out;
}

void print(const Io& io, const Json& body) { io.out << lapilli::json::stringify(body, 2) << "\n"; }

int request_command(const Args& args, const Io& io) {
    const std::string exchange = node_path::resolve({required(args, "--exchange")});
    const std::string repo = node_path::resolve({required(args, "--repo")});
    const std::string head_sha = required(args, "--head");
    const auto cmake = option(args, "--cmake");
    const auto ttl = option(args, "--ttl-hours");
    const std::vector<ManifestEntry> inputs = build_input_manifest(repo, head_sha, repeated(args, "--input"));
    RequestParams params;
    params.pull_request_id = required(args, "--pr");
    params.pull_request_number = number_of_text(required(args, "--number"));
    params.repository = required(args, "--repository");
    params.head_sha = head_sha;
    params.run_id = required(args, "--run");
    std::tie(params.shard_index, params.shard_count) = parse_shard_option(required(args, "--shard"));
    params.tests = repeated(args, "--test");
    params.environment = Json::object();
    params.environment["os"] = required(args, "--os");
    params.environment["arch"] = required(args, "--arch");
    params.environment["toolchain"] = parse_toolchain(required(args, "--toolchain"));
    if (cmake) params.environment["cmake"] = *cmake;
    params.inputs = inputs;
    if (ttl) params.ttl_hours = number_of_text(*ttl);
    const Json request = build_request(params, now_ms());
    const std::string outbox = write_outbox(exchange, request, inputs);
    Json body = Json::object();
    body["requestId"] = request["requestId"];
    body["requestDigest"] = digest_of(request);
    body["outbox"] = outbox;
    body["inputs"] = request["inputs"].size();
    body["expiresAt"] = request["expiresAt"];
    print(io, body);
    return 0;
}

int ingest_command(const Args& args, const Io& io) {
    const std::string exchange = node_path::resolve({required(args, "--exchange")});
    const Received received = read_result_dir(node_path::resolve({required(args, "--result")}));
    const Json* raw_id = (received.raw.is_object() || received.raw.is_array()) ? js::get(&received.raw, "requestId") : nullptr;
    const std::optional<std::string> request_id = is_string(raw_id) ? std::optional<std::string>(str(raw_id)) : std::nullopt;
    const std::vector<Json> ledger = read_ledger(exchange);
    std::vector<const Json*> prior;
    for (const Json& record : ledger) {
        const Json* id = (record.is_object() || record.is_array()) ? js::get(&record, "requestId") : nullptr;
        if (request_id ? js::equals(id, *request_id) : (id != nullptr && id->is_null())) prior.push_back(&record);
    }
    const std::optional<Json> request = request_id && !request_id->empty() ? load_request(exchange, *request_id) : std::nullopt;
    const Json verdict = classify_result(received.raw, request ? &*request : nullptr, received.log_bytes, prior);
    const std::string archived_at = archive_result(exchange, request_id, received);
    Json record = Json::object();
    record["recordedAt"] = iso_from_ms(now_ms());
    js::spread_into(record, verdict);
    record["archivedAt"] = archived_at;
    const Json* classification = js::get(&verdict, "classification");
    if (!js::equals(classification, "duplicate")) append_ledger(exchange, record);
    print(io, record);
    return js::equals(classification, "invalid") || js::equals(classification, "rejected") ? 2 : 0;
}

int status_command(const Args& args, const Io& io) {
    const std::string exchange = node_path::resolve({required(args, "--exchange")});
    const std::vector<Json> records = read_ledger(exchange);
    const std::vector<Json> requests = load_all_requests(exchange);
    const std::string run_id = required(args, "--run");
    const std::string head_sha = required(args, "--head");
    print(io, summarize_run(records, requests, run_id, head_sha));
    return 0;
}

} // namespace
} // namespace cloud_build

std::optional<int> run_cloud_build_command(const Args& args, const Env&, const Io& io) {
    if (args.empty() || args[0] != "cloud-build") return std::nullopt;
    const std::string sub = args.size() > 1 ? args[1] : std::string();
    const Args rest(args.begin() + std::min<std::size_t>(2, args.size()), args.end());
    if (args.size() > 1 && sub == "request") return cloud_build::request_command(rest, io);
    if (args.size() > 1 && sub == "ingest") return cloud_build::ingest_command(rest, io);
    if (args.size() > 1 && sub == "status") return cloud_build::status_command(rest, io);
    throw CliError("usage: revisor cloud-build <request|ingest|status> ...");
}

} // namespace revisor::cli
