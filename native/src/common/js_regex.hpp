// Domain: node-semantics
// A JavaScript RegExp on top of Boost.Regex, for the patterns Revisor's Node code writes.
//
// Matching runs over UTF-16 code units (held in wchar_t), so lengths, `.` and quantifier
// counts are the ones JavaScript sees. The JS source is translated to a Boost pattern that
// does not depend on the C++ locale:
//   - \d \w \s \b \B and their negations become explicit ASCII / JS-whitespace classes;
//   - `.` excludes JS line terminators; `^` `$` are \A \z (or line anchors with the m flag);
//   - the i flag expands ASCII letters into both cases (JS non-unicode case folding never
//     maps a non-ASCII unit onto an ASCII letter, and Revisor's patterns are ASCII);
//   - a `{` that is not a quantifier is a literal, as Annex B allows.
// Unsupported syntax (the u / v / y flags, \c, \p, class escapes \D \W \S inside a set)
// throws JsRegexError at construction, so a pattern that would mean something else never
// compiles silently.
#pragma once

#include <cstddef>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace revisor::js {

class JsRegexError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

struct RegexMatch {
    /** Start of the match in UTF-16 code units. */
    std::size_t index = 0;
    /** End of the match in UTF-16 code units. */
    std::size_t end = 0;
    /** [0] is the whole match; an unmatched group is nullopt (undefined in JS). UTF-8. */
    std::vector<std::optional<std::string>> groups;
};

class JsRegex {
public:
    /** `new RegExp(source, flags)`; flags may hold i, m, s, g (g only changes nothing here). */
    JsRegex(std::string_view source, std::string_view flags = "");
    ~JsRegex();
    JsRegex(JsRegex&&) noexcept;
    JsRegex& operator=(JsRegex&&) noexcept;
    JsRegex(const JsRegex&) = delete;
    JsRegex& operator=(const JsRegex&) = delete;

    /** RegExp#test on a UTF-8 string (without g: from index 0). */
    [[nodiscard]] bool test(std::string_view utf8) const;
    /** RegExp#test on text already converted with to_units (to test many patterns on one line). */
    [[nodiscard]] bool test_units(std::wstring_view units) const;
    /** RegExp#exec from UTF-16 index `from`. */
    [[nodiscard]] std::optional<RegexMatch> exec(std::string_view utf8, std::size_t from = 0) const;
    /** String#matchAll with the g flag (an empty match moves on by one unit, as without u). */
    [[nodiscard]] std::vector<RegexMatch> match_all(std::string_view utf8) const;
    /** The Boost pattern the source was translated to (for tests and error messages). */
    [[nodiscard]] const std::wstring& translated() const noexcept;
    [[nodiscard]] const std::string& source() const noexcept { return source_; }

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
    std::string source_;
};

/** Translates a JS pattern to Boost syntax over UTF-16 units (exposed for tests). */
std::wstring translate_js_pattern(std::u16string_view source, bool ignore_case, bool multiline, bool dot_all);

/** UTF-8 -> UTF-16 units widened into wchar_t (invalid UTF-8 as U+FFFD, like Lapilli's to_utf16). */
std::wstring to_units(std::string_view utf8);
/** The inverse of to_units (lone surrogates become U+FFFD). */
std::string from_units(std::wstring_view units);

/** String#replace(regex, replacer): every match when `global`, else the first; the replacer gets the match. */
std::string replace(const JsRegex& regex, std::string_view utf8,
                    const std::function<std::string(const RegexMatch&)>& replacer, bool global = true);

/** String#split(/\r?\n/). */
std::vector<std::string> split_lines(std::string_view text);

} // namespace revisor::js
