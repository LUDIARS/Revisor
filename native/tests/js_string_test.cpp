// Domain: node-semantics
#include "common/js_string.hpp"

#include "lapilli/test/check.hpp"

#include <string>

using namespace revisor::js;

LAPILLI_TEST("toLowerCase follows the generated Unicode mapping") {
    LAPILLI_CHECK_EQ(to_lower_case("ABC xyz"), std::string("abc xyz"));
    LAPILLI_CHECK_EQ(to_lower_case("ÄÖÜ ÑÉ"), std::string("äöü ñé"));
    LAPILLI_CHECK_EQ(to_lower_case("ＡＢＣ"), std::string("ａｂｃ"));
    LAPILLI_CHECK_EQ(to_lower_case("ДОМ"), std::string("дом"));
    LAPILLI_CHECK_EQ(to_lower_case("İ"), std::string("i\xCC\x87"));
    LAPILLI_CHECK_EQ(to_lower_case("日本語"), std::string("日本語"));
}

LAPILLI_TEST("capital sigma takes the final form only at the end of a word") {
    LAPILLI_CHECK_EQ(to_lower_case("ΣΟΦΙΑΣ"), std::string("σοφιας"));
    LAPILLI_CHECK_EQ(to_lower_case("ΟΔΟΣ ΣΟΦΙΑ"), std::string("οδος σοφια"));
    LAPILLI_CHECK_EQ(to_lower_case("Σ"), std::string("σ"));
}

LAPILLI_TEST("trim strips JS white space, including ideographic space and BOM") {
    LAPILLI_CHECK_EQ(trim("\t a b \n"), std::string("a b"));
    LAPILLI_CHECK_EQ(trim("\xE3\x80\x80x\xEF\xBB\xBF"), std::string("x"));
    LAPILLI_CHECK_EQ(trim("   "), std::string(""));
}

LAPILLI_TEST("letters and numbers, UTF-16 length, lossy decoding") {
    LAPILLI_CHECK(is_letter_or_number(U'a'));
    LAPILLI_CHECK(is_letter_or_number(U'火'));
    LAPILLI_CHECK(is_letter_or_number(U'٣'));
    LAPILLI_CHECK(!is_letter_or_number(U'_'));
    LAPILLI_CHECK(!is_letter_or_number(U'-'));
    LAPILLI_CHECK_EQ(utf16_length("a😀"), std::size_t(3));
    LAPILLI_CHECK_EQ(decode_utf8_lossy("a\xFF" "b"), std::string("a\xEF\xBF\xBD" "b"));
    LAPILLI_CHECK_EQ(decode_utf8_lossy("\xE6\x97"), std::string("\xEF\xBF\xBD"));
}
