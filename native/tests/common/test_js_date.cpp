// Domain: node-semantics
#include "common/js_date.hpp"

#include "lapilli/test/check.hpp"

#include <string>

using namespace revisor::js;

// Every expected text is what Node prints for the same number.
LAPILLI_TEST("toISOString splits days and times on both sides of 1970") {
    LAPILLI_CHECK_EQ(iso_time(0), std::string("1970-01-01T00:00:00.000Z"));
    LAPILLI_CHECK_EQ(iso_time(-1), std::string("1969-12-31T23:59:59.999Z"));
    LAPILLI_CHECK_EQ(iso_time(-86'400'000), std::string("1969-12-31T00:00:00.000Z"));
    LAPILLI_CHECK_EQ(iso_time(951'782'400'000), std::string("2000-02-29T00:00:00.000Z"));
    LAPILLI_CHECK_EQ(iso_time(1'766'000'000'123), std::string("2025-12-17T19:33:20.123Z"));
}

LAPILLI_TEST("toISOString writes years outside 0-9999 with a sign and six digits") {
    LAPILLI_CHECK_EQ(iso_time(253'402'300'799'999), std::string("9999-12-31T23:59:59.999Z"));
    LAPILLI_CHECK_EQ(iso_time(253'402'300'800'000), std::string("+010000-01-01T00:00:00.000Z"));
    LAPILLI_CHECK_EQ(iso_time(-62'167'219'200'000), std::string("0000-01-01T00:00:00.000Z"));
    LAPILLI_CHECK_EQ(iso_time(-62'167'219'200'001), std::string("-000001-12-31T23:59:59.999Z"));
}

LAPILLI_TEST("toUTCString names the day of the week") {
    LAPILLI_CHECK_EQ(utc_time(0), std::string("Thu, 01 Jan 1970 00:00:00 GMT"));
    LAPILLI_CHECK_EQ(utc_time(-86'400'001), std::string("Tue, 30 Dec 1969 23:59:59 GMT"));
    LAPILLI_CHECK_EQ(utc_time(1'766'000'000'123), std::string("Wed, 17 Dec 2025 19:33:20 GMT"));
}

LAPILLI_TEST("the clock moves forward and prints as an ISO text") {
    const long long before = now_millis();
    const std::string text = iso_now();
    LAPILLI_CHECK(text >= iso_time(before));
    LAPILLI_CHECK(text <= iso_time(now_millis()));
}
