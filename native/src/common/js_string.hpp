// Domain: node-semantics
// String helpers that follow String.prototype behaviour on UTF-8 text.
#pragma once

#include <string>
#include <string_view>
#include <vector>

namespace revisor::js {

/**
 * String#toLowerCase, from the mapping of the Node that generated unicode_data.inc
 * (native/scripts/gen-unicode-tables.mjs), with the Final_Sigma rule for Σ.
 */
std::string to_lower_case(std::string_view utf8);

/** String#trim: strips the JS white space and line terminators at both ends. */
std::string trim(std::string_view utf8);

/** True for a code point that String#trim and \s treat as white space. */
bool is_js_space(char32_t cp) noexcept;

/** \p{L} or \p{N} (the boundary class of a word-matched confidential term). */
bool is_letter_or_number(char32_t cp) noexcept;

/** The code points of `utf8`. */
std::vector<char32_t> code_points(std::string_view utf8);

/** Bytes decoded as fs.readFileSync(path, "utf8") does: each bad sequence becomes U+FFFD. */
std::string decode_utf8_lossy(std::string_view bytes);

/** The length of `utf8` in UTF-16 code units (String#length). */
std::size_t utf16_length(std::string_view utf8) noexcept;

/** Buffer.from(text, "base64"): both alphabets, other characters skipped, stops at '='. */
std::string node_base64_decode(std::string_view text);

} // namespace revisor::js
