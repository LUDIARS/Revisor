// Domain: local-pr-lifecycle
#include "cli/cloud_build_support.hpp"

#include "cli/cloud_build.hpp"
#include "common/js_ops.hpp"
#include "common/js_regex.hpp"
#include "common/node_path.hpp"
#include "lapilli/crypto.hpp"
#include "lapilli/fs.hpp"

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <ctime>
#include <filesystem>
#include <system_error>

namespace revisor::cli::cloud_build {
namespace {

namespace stdfs = std::filesystem;

constexpr double kDayMs = 24.0 * 60 * 60 * 1000;

bool id_char(char c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-';
}
bool word_char(char c) { return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_'; }

bool lower_hex(char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); }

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

bool all_of(std::string_view text, bool (*accept)(char)) {
    for (char c : text)
        if (!accept(c)) return false;
    return true;
}

bool repo_char(char c) { return word_char(c) || c == '.' || c == '-'; }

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

Json iso_time(const Json* value, const std::string& label) {
    if (!is_string(value) || !parse_iso_time(str(value))) fail(label + " must be an ISO time.");
    return *value;
}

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

} // namespace revisor::cli::cloud_build
