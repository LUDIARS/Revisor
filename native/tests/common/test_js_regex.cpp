// Domain: node-semantics
#include "common/js_regex.hpp"

#include "lapilli/test/check.hpp"

#include <string>

using revisor::js::JsRegex;
using revisor::js::JsRegexError;

LAPILLI_TEST("anchors are whole-string without m") {
    const JsRegex re("^a$");
    LAPILLI_CHECK(re.test("a"));
    LAPILLI_CHECK(!re.test("a\n"));
    LAPILLI_CHECK(!re.test("b\na"));
    const JsRegex multi("^a$", "m");
    LAPILLI_CHECK(multi.test("b\na"));
    LAPILLI_CHECK(multi.test("a\nb"));
}

LAPILLI_TEST("word boundary and digit classes are ASCII") {
    const JsRegex re(R"(\bab\d\b)");
    LAPILLI_CHECK(re.test("x ab1 y"));
    LAPILLI_CHECK(!re.test("xab1"));
    // é is not a word character for JS without the u flag, so the boundary holds.
    LAPILLI_CHECK(re.test("\xC3\xA9" "ab1"));
    LAPILLI_CHECK(!JsRegex(R"(\d)").test("\xD9\xA3"));  // Arabic-Indic three
}

LAPILLI_TEST("ignore case folds ASCII letters only") {
    const JsRegex re("secret[a-c]", "i");
    LAPILLI_CHECK(re.test("SECRETB"));
    LAPILLI_CHECK(re.test("Secretc"));
    LAPILLI_CHECK(!re.test("secretd"));
    // KELVIN SIGN does not fold onto k in JS non-unicode mode.
    LAPILLI_CHECK(!JsRegex("k", "i").test("\xE2\x84\xAA"));
}

LAPILLI_TEST("dot excludes line terminators and counts UTF-16 units") {
    LAPILLI_CHECK(!JsRegex("^.$").test("\n"));
    LAPILLI_CHECK(JsRegex("^..$").test("\xF0\x9F\x98\x80"));  // one astral char = two units
    LAPILLI_CHECK(JsRegex("^[^x]{2}$").test("\xF0\x9F\x98\x80"));
    LAPILLI_CHECK(JsRegex("^.$", "s").test("\n"));
}

LAPILLI_TEST("lookahead, groups and literal braces") {
    const JsRegex re(R"(^(?!(?:.*\/)?node_modules\/)(?:.*\/)?CMakeLists\.txt$)", "i");
    LAPILLI_CHECK(re.test("src/cmakelists.txt"));
    LAPILLI_CHECK(!re.test("a/node_modules/x/CMakeLists.txt"));
    LAPILLI_CHECK(JsRegex(R"(\$\{)").test("x ${y}"));
    LAPILLI_CHECK(JsRegex(R"(a{2})").test("aa"));
    LAPILLI_CHECK(JsRegex(R"(a{,2})").test("a{,2}"));
}

LAPILLI_TEST("exec returns groups and UTF-16 indices") {
    const auto match = JsRegex(R"(@@ -\d+(?:,\d+)? \+(\d+)(?:,\d+)? @@)").exec("@@ -1,2 +30,4 @@ fn");
    LAPILLI_CHECK(match.has_value());
    LAPILLI_CHECK_EQ(match->groups.at(1).value(), std::string("30"));
    LAPILLI_CHECK_EQ(match->index, std::size_t{0});
    const auto optional = JsRegex("(a)|(b)").exec("b");
    LAPILLI_CHECK(!optional->groups.at(1).has_value());
    LAPILLI_CHECK_EQ(optional->groups.at(2).value(), std::string("b"));
}

LAPILLI_TEST("unsupported syntax is refused") {
    LAPILLI_CHECK_THROWS(JsRegex("a", "u"));
    LAPILLI_CHECK_THROWS(JsRegex(R"(\p{L})"));
    LAPILLI_CHECK_THROWS(JsRegex(R"([\W])"));
}

LAPILLI_TEST("split_lines matches split(/\\r?\\n/)") {
    const auto lines = revisor::js::split_lines("a\r\nb\nc\r\r\n");
    LAPILLI_CHECK_EQ(lines.size(), std::size_t{4});
    LAPILLI_CHECK_EQ(lines[2], std::string("c\r"));
    LAPILLI_CHECK_EQ(lines[3], std::string(""));
}
