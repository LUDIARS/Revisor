// Domain: node-semantics
#include "common/js_regex.hpp"

#include "lapilli/text.hpp"

#include <boost/regex.hpp>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <utility>

namespace revisor::js {
namespace {

constexpr std::wstring_view kWord = L"A-Za-z0-9_";
// JS WhiteSpace + LineTerminator (what \s matches without the u flag).
constexpr std::wstring_view kSpace =
    L"\\x{09}-\\x{0D}\\x{20}\\x{A0}\\x{1680}\\x{2000}-\\x{200A}\\x{2028}\\x{2029}\\x{202F}\\x{205F}\\x{3000}\\x{FEFF}";
constexpr std::wstring_view kLineTerminators = L"\\x{0A}\\x{0D}\\x{2028}\\x{2029}";

std::wstring hex_unit(std::uint32_t unit) {
    char buffer[16];
    std::snprintf(buffer, sizeof buffer, "\\x{%X}", static_cast<unsigned>(unit));
    return std::wstring(buffer, buffer + std::char_traits<char>::length(buffer));
}

bool is_ascii_alnum(char16_t c) {
    return (c >= u'0' && c <= u'9') || (c >= u'a' && c <= u'z') || (c >= u'A' && c <= u'Z');
}

int hex_value(char16_t c) {
    if (c >= u'0' && c <= u'9') return c - u'0';
    if (c >= u'a' && c <= u'f') return c - u'a' + 10;
    if (c >= u'A' && c <= u'F') return c - u'A' + 10;
    return -1;
}

[[noreturn]] void unsupported(std::u16string_view source, const char* what) {
    throw JsRegexError(std::string("unsupported RegExp syntax (") + what + "): /" + lapilli::text::to_utf8(source) + "/");
}

class Translator {
public:
    Translator(std::u16string_view source, bool ignore_case, bool multiline, bool dot_all)
        : src_(source), icase_(ignore_case), multiline_(multiline), dot_all_(dot_all) {}

    std::wstring run() {
        while (pos_ < src_.size()) {
            const char16_t c = src_[pos_];
            switch (c) {
            case u'\\': escape_outside(); break;
            case u'[': char_class(); break;
            case u'.':
                ++pos_;
                out_ += dot_all_ ? std::wstring(L"[\\x{0}-\\x{FFFF}]") : L"[^" + std::wstring(kLineTerminators) + L"]";
                break;
            case u'^':
                ++pos_;
                out_ += multiline_ ? L"(?:\\A|(?<=[" + std::wstring(kLineTerminators) + L"]))" : std::wstring(L"\\A");
                break;
            case u'$':
                ++pos_;
                out_ += multiline_ ? L"(?=[" + std::wstring(kLineTerminators) + L"]|\\z)" : std::wstring(L"\\z");
                break;
            case u'(': group_open(); break;
            case u'{':
                if (is_quantifier_brace()) {
                    copy_until(u'}');
                } else {
                    ++pos_;
                    literal(c);
                }
                break;
            case u'}':
                ++pos_;
                literal(c);
                break;
            case u')': case u'|': case u'*': case u'+': case u'?':
                ++pos_;
                out_ += static_cast<wchar_t>(c);
                break;
            default:
                ++pos_;
                literal(c);
                break;
            }
        }
        return out_;
    }

private:
    std::u16string_view src_;
    bool icase_;
    bool multiline_;
    bool dot_all_;
    std::size_t pos_ = 0;
    std::wstring out_;

    void literal(char16_t c) {
        if (icase_ && ((c >= u'a' && c <= u'z') || (c >= u'A' && c <= u'Z'))) {
            const char16_t lower = (c >= u'A' && c <= u'Z') ? static_cast<char16_t>(c + 32) : c;
            out_ += L"[";
            out_ += static_cast<wchar_t>(lower);
            out_ += static_cast<wchar_t>(lower - 32);
            out_ += L"]";
        } else if (is_ascii_alnum(c) || c == u'_' || c == u' ') {
            out_ += static_cast<wchar_t>(c);
        } else {
            // Punctuation goes out as \x{..}: a backslash would not do, Boost reads \< \> \` \'
            // as assertions.
            out_ += hex_unit(c);
        }
    }

    bool is_quantifier_brace() const {
        std::size_t i = pos_ + 1;
        std::size_t digits = 0;
        while (i < src_.size() && src_[i] >= u'0' && src_[i] <= u'9') { ++i; ++digits; }
        if (digits == 0) return false;
        if (i < src_.size() && src_[i] == u',') {
            ++i;
            while (i < src_.size() && src_[i] >= u'0' && src_[i] <= u'9') ++i;
        }
        return i < src_.size() && src_[i] == u'}';
    }

    void copy_until(char16_t end) {
        while (pos_ < src_.size()) {
            const char16_t c = src_[pos_++];
            out_ += static_cast<wchar_t>(c);
            if (c == end) return;
        }
    }

    void group_open() {
        ++pos_;
        out_ += L"(";
        if (pos_ < src_.size() && src_[pos_] == u'?') {
            // (?: (?= (?! (?<= (?<! (?<name>
            std::size_t i = pos_ + 1;
            if (i < src_.size() && (src_[i] == u':' || src_[i] == u'=' || src_[i] == u'!')) {
                out_ += L"?";
                out_ += static_cast<wchar_t>(src_[i]);
                pos_ = i + 1;
                return;
            }
            if (i < src_.size() && src_[i] == u'<') {
                if (i + 1 < src_.size() && (src_[i + 1] == u'=' || src_[i + 1] == u'!')) {
                    out_ += L"?<";
                    out_ += static_cast<wchar_t>(src_[i + 1]);
                    pos_ = i + 2;
                    return;
                }
                out_ += L"?<";
                pos_ = i + 1;
                while (pos_ < src_.size() && src_[pos_] != u'>') {
                    const char16_t c = src_[pos_++];
                    if (!(is_ascii_alnum(c) || c == u'_' || c == u'$')) unsupported(src_, "group name");
                    out_ += static_cast<wchar_t>(c);
                }
                if (pos_ >= src_.size()) unsupported(src_, "unterminated group name");
                ++pos_;
                out_ += L">";
                return;
            }
            unsupported(src_, "group modifier");
        }
    }

    // Reads \uXXXX / \xHH after the backslash and letter; returns the unit or -1.
    long read_hex(std::size_t count) {
        if (pos_ + count > src_.size()) return -1;
        long value = 0;
        for (std::size_t k = 0; k < count; ++k) {
            const int h = hex_value(src_[pos_ + k]);
            if (h < 0) return -1;
            value = value * 16 + h;
        }
        pos_ += count;
        return value;
    }

    void escape_outside() {
        ++pos_;
        if (pos_ >= src_.size()) unsupported(src_, "trailing backslash");
        const char16_t c = src_[pos_++];
        switch (c) {
        case u'd': out_ += L"[0-9]"; return;
        case u'D': out_ += L"[^0-9]"; return;
        case u'w': out_ += L"[" + std::wstring(kWord) + L"]"; return;
        case u'W': out_ += L"[^" + std::wstring(kWord) + L"]"; return;
        case u's': out_ += L"[" + std::wstring(kSpace) + L"]"; return;
        case u'S': out_ += L"[^" + std::wstring(kSpace) + L"]"; return;
        // Boost's own \b / \B: JsTraits makes every unit from U+0080 a non-word unit, so the
        // word class is JS's [A-Za-z0-9_] (spelling it out as lookarounds was 25x slower).
        case u'b': out_ += L"\\b"; return;
        case u'B': out_ += L"\\B"; return;
        case u'n': out_ += L"\\x{A}"; return;
        case u'r': out_ += L"\\x{D}"; return;
        case u't': out_ += L"\\x{9}"; return;
        case u'f': out_ += L"\\x{C}"; return;
        case u'v': out_ += L"\\x{B}"; return;
        case u'0':
            if (pos_ < src_.size() && src_[pos_] >= u'0' && src_[pos_] <= u'9') unsupported(src_, "octal escape");
            out_ += L"\\x{0}";
            return;
        case u'u': {
            const long value = read_hex(4);
            if (value < 0) unsupported(src_, "\\u escape");
            literal(static_cast<char16_t>(value));
            return;
        }
        case u'x': {
            const long value = read_hex(2);
            if (value < 0) unsupported(src_, "\\x escape");
            literal(static_cast<char16_t>(value));
            return;
        }
        case u'k': {
            if (pos_ >= src_.size() || src_[pos_] != u'<') unsupported(src_, "\\k");
            out_ += L"\\k";
            copy_until(u'>');
            return;
        }
        default:
            break;
        }
        if (c >= u'1' && c <= u'9') {
            out_ += L"\\";
            out_ += static_cast<wchar_t>(c);
            while (pos_ < src_.size() && src_[pos_] >= u'0' && src_[pos_] <= u'9') out_ += static_cast<wchar_t>(src_[pos_++]);
            return;
        }
        if (is_ascii_alnum(c)) unsupported(src_, "letter escape");
        // Identity escape of punctuation or a non-ASCII unit: the character itself.
        literal_exact(c);
    }

    void literal_exact(char16_t c) { literal(c); }

    // ---- character classes ------------------------------------------------------------------
    struct Range {
        std::uint32_t lo;
        std::uint32_t hi;
    };

    // One atom of a set: a single unit, or a class escape expanded to ranges.
    bool class_atom(std::vector<Range>& ranges, std::uint32_t& single) {
        const char16_t c = src_[pos_++];
        if (c != u'\\') {
            single = c;
            return true;
        }
        if (pos_ >= src_.size()) unsupported(src_, "trailing backslash in class");
        const char16_t e = src_[pos_++];
        switch (e) {
        case u'd': ranges.push_back({u'0', u'9'}); return false;
        case u'w':
            ranges.push_back({u'A', u'Z'});
            ranges.push_back({u'a', u'z'});
            ranges.push_back({u'0', u'9'});
            ranges.push_back({u'_', u'_'});
            return false;
        case u's':
            for (const Range r : {Range{0x09, 0x0D}, Range{0x20, 0x20}, Range{0xA0, 0xA0}, Range{0x1680, 0x1680},
                                  Range{0x2000, 0x200A}, Range{0x2028, 0x2029}, Range{0x202F, 0x202F},
                                  Range{0x205F, 0x205F}, Range{0x3000, 0x3000}, Range{0xFEFF, 0xFEFF}})
                ranges.push_back(r);
            return false;
        case u'D': case u'W': case u'S': unsupported(src_, "negated class escape inside a set");
        case u'b': single = 0x08; return true;
        case u'n': single = 0x0A; return true;
        case u'r': single = 0x0D; return true;
        case u't': single = 0x09; return true;
        case u'f': single = 0x0C; return true;
        case u'v': single = 0x0B; return true;
        case u'0': single = 0; return true;
        case u'u': {
            const long value = read_hex(4);
            if (value < 0) unsupported(src_, "\\u escape in class");
            single = static_cast<std::uint32_t>(value);
            return true;
        }
        case u'x': {
            const long value = read_hex(2);
            if (value < 0) unsupported(src_, "\\x escape in class");
            single = static_cast<std::uint32_t>(value);
            return true;
        }
        default: break;
        }
        if (is_ascii_alnum(e)) unsupported(src_, "letter escape in class");
        single = e;
        return true;
    }

    void char_class() {
        ++pos_;
        bool negate = false;
        if (pos_ < src_.size() && src_[pos_] == u'^') {
            negate = true;
            ++pos_;
        }
        std::vector<Range> ranges;
        bool closed = false;
        while (pos_ < src_.size()) {
            if (src_[pos_] == u']') {
                ++pos_;
                closed = true;
                break;
            }
            std::uint32_t lo = 0;
            if (!class_atom(ranges, lo)) continue;
            // A range lo-hi, unless '-' is last or the other side is a class escape.
            if (pos_ + 1 < src_.size() && src_[pos_] == u'-' && src_[pos_ + 1] != u']') {
                const std::size_t save = pos_;
                ++pos_;
                std::vector<Range> escape_ranges;
                std::uint32_t hi = 0;
                if (class_atom(escape_ranges, hi)) {
                    if (hi < lo) throw JsRegexError("Range out of order in character class: /" + lapilli::text::to_utf8(src_) + "/");
                    ranges.push_back({lo, hi});
                } else {
                    // [a-\d]: Annex B reads '-' as a literal.
                    (void)save;
                    ranges.push_back({lo, lo});
                    ranges.push_back({u'-', u'-'});
                    for (const Range& r : escape_ranges) ranges.push_back(r);
                }
                continue;
            }
            ranges.push_back({lo, lo});
        }
        if (!closed) unsupported(src_, "unterminated class");
        if (icase_) {
            const std::size_t n = ranges.size();
            for (std::size_t k = 0; k < n; ++k) {
                const Range r = ranges[k];
                // lower-case letters in range -> upper, and the reverse
                const std::uint32_t llo = std::max<std::uint32_t>(r.lo, u'a');
                const std::uint32_t lhi = std::min<std::uint32_t>(r.hi, u'z');
                if (llo <= lhi) ranges.push_back({llo - 32, lhi - 32});
                const std::uint32_t ulo = std::max<std::uint32_t>(r.lo, u'A');
                const std::uint32_t uhi = std::min<std::uint32_t>(r.hi, u'Z');
                if (ulo <= uhi) ranges.push_back({ulo + 32, uhi + 32});
            }
        }
        if (ranges.empty()) {
            // [] never matches; [^] matches any unit.
            out_ += negate ? L"[\\x{0}-\\x{FFFF}]" : L"(?!)";
            return;
        }
        out_ += negate ? L"[^" : L"[";
        for (const Range& r : ranges) {
            out_ += hex_unit(r.lo);
            if (r.hi != r.lo) {
                out_ += L"-";
                out_ += hex_unit(r.hi);
            }
        }
        out_ += L"]";
    }
};

} // namespace

// Character classification for Boost: ASCII as the classic locale has it, nothing above U+007F.
// Only \b / \B reach it (every other class is translated to explicit ranges), and JS without the
// u flag knows no word character outside ASCII.
struct JsTraits : boost::regex_traits<wchar_t> {
    bool isctype(wchar_t c, char_class_type mask) const {
        if (static_cast<std::uint32_t>(c) >= 0x80) return false;
        return boost::regex_traits<wchar_t>::isctype(c, mask);
    }
};
using Regex = boost::basic_regex<wchar_t, JsTraits>;

std::wstring to_units(std::string_view utf8) {
    const std::u16string units = lapilli::text::to_utf16(utf8);
    return std::wstring(units.begin(), units.end());
}

std::string from_units(std::wstring_view units) {
    std::u16string narrow;
    narrow.reserve(units.size());
    for (const wchar_t c : units) narrow.push_back(static_cast<char16_t>(c));
    return lapilli::text::to_utf8(narrow);
}

std::wstring translate_js_pattern(std::u16string_view source, bool ignore_case, bool multiline, bool dot_all) {
    return Translator(source, ignore_case, multiline, dot_all).run();
}

struct JsRegex::Impl {
    std::wstring translated;
    Regex regex;
};

JsRegex::JsRegex(std::string_view source, std::string_view flags) : impl_(std::make_unique<Impl>()), source_(source) {
    bool ignore_case = false;
    bool multiline = false;
    bool dot_all = false;
    for (const char f : flags) {
        switch (f) {
        case 'i': ignore_case = true; break;
        case 'm': multiline = true; break;
        case 's': dot_all = true; break;
        case 'g': break;
        default: throw JsRegexError(std::string("unsupported RegExp flag: ") + f);
        }
    }
    impl_->translated = translate_js_pattern(lapilli::text::to_utf16(source), ignore_case, multiline, dot_all);
    try {
        impl_->regex.assign(impl_->translated, boost::regex::perl | boost::regex::no_mod_m | boost::regex::no_mod_s);
    } catch (const boost::regex_error& error) {
        throw JsRegexError("invalid RegExp /" + std::string(source) + "/: " + error.what());
    }
}

JsRegex::~JsRegex() = default;
JsRegex::JsRegex(JsRegex&&) noexcept = default;
JsRegex& JsRegex::operator=(JsRegex&&) noexcept = default;

const std::wstring& JsRegex::translated() const noexcept { return impl_->translated; }

bool JsRegex::test(std::string_view utf8) const { return test_units(to_units(utf8)); }

bool JsRegex::test_units(std::wstring_view units) const {
    return boost::regex_search(units.begin(), units.end(), impl_->regex, boost::match_default);
}

namespace {

std::optional<RegexMatch> exec_units(const std::wstring& units, std::size_t from,
                                     const boost::basic_regex<wchar_t, JsTraits>& regex) {
    if (from > units.size()) return std::nullopt;
    boost::match_results<std::wstring::const_iterator> match;
    // match_prev_avail: lookbehind and \b see the units before `from`, as lastIndex does in JS.
    auto flags = boost::match_default;
    if (from > 0) flags |= boost::match_prev_avail;
    if (!boost::regex_search(units.cbegin() + static_cast<std::ptrdiff_t>(from), units.cend(), match, regex, flags))
        return std::nullopt;
    RegexMatch result;
    result.index = static_cast<std::size_t>(match[0].first - units.cbegin());
    result.end = static_cast<std::size_t>(match[0].second - units.cbegin());
    for (std::size_t k = 0; k < match.size(); ++k) {
        if (match[k].matched) result.groups.emplace_back(from_units(std::wstring(match[k].first, match[k].second)));
        else result.groups.emplace_back(std::nullopt);
    }
    return result;
}

} // namespace

std::optional<RegexMatch> JsRegex::exec(std::string_view utf8, std::size_t from) const {
    return exec_units(to_units(utf8), from, impl_->regex);
}

std::vector<RegexMatch> JsRegex::match_all(std::string_view utf8) const {
    const std::wstring units = to_units(utf8);
    std::vector<RegexMatch> all;
    std::size_t from = 0;
    while (auto match = exec_units(units, from, impl_->regex)) {
        from = match->end == match->index ? match->end + 1 : match->end;
        all.push_back(std::move(*match));
    }
    return all;
}

std::string replace(const JsRegex& regex, std::string_view utf8,
                    const std::function<std::string(const RegexMatch&)>& replacer, bool global) {
    const std::wstring units = to_units(utf8);
    std::vector<RegexMatch> matches;
    if (global) {
        matches = regex.match_all(utf8);
    } else if (auto first = regex.exec(utf8)) {
        matches.push_back(std::move(*first));
    }
    std::string out;
    std::size_t at = 0;
    for (const RegexMatch& match : matches) {
        out += from_units(std::wstring_view(units).substr(at, match.index - at));
        out += replacer(match);
        at = match.end;
    }
    out += from_units(std::wstring_view(units).substr(at));
    return out;
}

std::vector<std::string> split_lines(std::string_view text) {
    std::vector<std::string> lines;
    std::size_t start = 0;
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (text[i] == '\n') {
            std::size_t end = i;
            if (end > start && text[end - 1] == '\r') --end;
            lines.emplace_back(text.substr(start, end - start));
            start = i + 1;
        }
    }
    lines.emplace_back(text.substr(start));
    return lines;
}

} // namespace revisor::js
