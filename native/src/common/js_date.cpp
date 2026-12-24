// Domain: node-semantics
// @spec SPEC-NATIVE-NODE-DATE
#include "common/js_date.hpp"

#include <array>
#include <chrono>
#include <cstdio>

namespace revisor::js {
namespace {

constexpr long long kDayMs = 86'400'000;

struct UtcParts {
    long long year = 0;
    int month = 0; // 1-12
    int day = 0;
    int weekday = 0; // 0 is Sunday
    int hour = 0;
    int minute = 0;
    int second = 0;
    int millisecond = 0;
};

/** The proleptic Gregorian calendar, for every year a JavaScript Date can hold. */
UtcParts utc_parts(long long ms) {
    const long long days = (ms >= 0 ? ms : ms - (kDayMs - 1)) / kDayMs;
    const auto rest = static_cast<int>(ms - days * kDayMs);
    const long long z = days + 719468;
    const long long era = (z >= 0 ? z : z - 146096) / 146097;
    const long long doe = z - era * 146097;
    const long long yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    const long long doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const long long mp = (5 * doy + 2) / 153;
    UtcParts parts;
    parts.day = static_cast<int>(doy - (153 * mp + 2) / 5 + 1);
    parts.month = static_cast<int>(mp < 10 ? mp + 3 : mp - 9);
    parts.year = yoe + era * 400 + (parts.month <= 2 ? 1 : 0);
    parts.weekday = static_cast<int>(((days % 7) + 11) % 7); // 1970-01-01 is a Thursday
    parts.hour = rest / 3'600'000;
    parts.minute = rest / 60'000 % 60;
    parts.second = rest / 1000 % 60;
    parts.millisecond = rest % 1000;
    return parts;
}

} // namespace

long long now_millis() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}

std::string iso_time(long long ms) {
    const UtcParts utc = utc_parts(ms);
    std::array<char, 64> text{};
    // Outside 0-9999 the year takes a sign and six digits.
    const bool plain = utc.year >= 0 && utc.year <= 9999;
    const char* const format = plain ? "%s%04lld-%02d-%02dT%02d:%02d:%02d.%03dZ" : "%s%06lld-%02d-%02dT%02d:%02d:%02d.%03dZ";
    std::snprintf(text.data(), text.size(), format, plain ? "" : (utc.year < 0 ? "-" : "+"), utc.year < 0 ? -utc.year : utc.year,
                  utc.month, utc.day, utc.hour, utc.minute, utc.second, utc.millisecond);
    return text.data();
}

std::string iso_now() { return iso_time(now_millis()); }

std::string utc_time(long long ms) {
    static constexpr std::array<const char*, 7> kDays{"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
    static constexpr std::array<const char*, 12> kMonths{"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                                         "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
    const UtcParts utc = utc_parts(ms);
    std::array<char, 64> text{};
    std::snprintf(text.data(), text.size(), "%s, %02d %s %s%04lld %02d:%02d:%02d GMT", kDays.at(static_cast<std::size_t>(utc.weekday)),
                  utc.day, kMonths.at(static_cast<std::size_t>(utc.month - 1)), utc.year < 0 ? "-" : "",
                  utc.year < 0 ? -utc.year : utc.year, utc.hour, utc.minute, utc.second);
    return text.data();
}

} // namespace revisor::js
