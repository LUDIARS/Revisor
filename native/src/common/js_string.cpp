// Domain: node-semantics
#include "common/js_string.hpp"

#include <algorithm>
#include <iterator>
#include <vector>

namespace revisor::js {
namespace {

// Decodes one code point at `i` and moves `i` past it. Bytes that do not start a valid
// sequence are returned as themselves (JSON input is valid UTF-8, so this is a fallback).
char32_t decode(std::string_view s, std::size_t& i) {
    const auto b0 = static_cast<unsigned char>(s[i]);
    auto cont = [&](std::size_t k) { return i + k < s.size() && (static_cast<unsigned char>(s[i + k]) & 0xC0) == 0x80; };
    if (b0 < 0x80) { ++i; return b0; }
    if ((b0 & 0xE0) == 0xC0 && cont(1)) {
        const char32_t cp = ((b0 & 0x1Fu) << 6) | (static_cast<unsigned char>(s[i + 1]) & 0x3Fu);
        i += 2;
        return cp;
    }
    if ((b0 & 0xF0) == 0xE0 && cont(1) && cont(2)) {
        const char32_t cp = ((b0 & 0x0Fu) << 12) | ((static_cast<unsigned char>(s[i + 1]) & 0x3Fu) << 6) |
                            (static_cast<unsigned char>(s[i + 2]) & 0x3Fu);
        i += 3;
        return cp;
    }
    if ((b0 & 0xF8) == 0xF0 && cont(1) && cont(2) && cont(3)) {
        const char32_t cp = ((b0 & 0x07u) << 18) | ((static_cast<unsigned char>(s[i + 1]) & 0x3Fu) << 12) |
                            ((static_cast<unsigned char>(s[i + 2]) & 0x3Fu) << 6) | (static_cast<unsigned char>(s[i + 3]) & 0x3Fu);
        i += 4;
        return cp;
    }
    ++i;
    return b0;
}

void encode(char32_t cp, std::string& out) {
    if (cp < 0x80) {
        out += static_cast<char>(cp);
    } else if (cp < 0x800) {
        out += static_cast<char>(0xC0 | (cp >> 6));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    } else if (cp < 0x10000) {
        out += static_cast<char>(0xE0 | (cp >> 12));
        out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    } else {
        out += static_cast<char>(0xF0 | (cp >> 18));
        out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
        out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    }
}

struct CodeRange {
    char32_t first;
    char32_t last;
};
struct LowerPair {
    char32_t from;
    char32_t to;
};
struct LowerMulti {
    char32_t from;
    char32_t to[3];
    std::size_t count;
};

#include "common/unicode_data.inc"

template <std::size_t N>
bool in_ranges(const CodeRange (&table)[N], char32_t cp) noexcept {
    const auto* it = std::upper_bound(std::begin(table), std::end(table), cp,
                                      [](char32_t value, const CodeRange& range) { return value < range.first; });
    return it != std::begin(table) && cp <= (it - 1)->last;
}

char32_t lower_single(char32_t cp) noexcept {
    const auto* it = std::lower_bound(std::begin(kLowerSingle), std::end(kLowerSingle), cp,
                                      [](const LowerPair& pair, char32_t value) { return pair.from < value; });
    return it != std::end(kLowerSingle) && it->from == cp ? it->to : cp;
}

bool is_cased(char32_t cp) noexcept { return in_ranges(kCasedRanges, cp); }
bool is_case_ignorable(char32_t cp) noexcept { return in_ranges(kCaseIgnorableRanges, cp); }

// SpecialCasing's Final_Sigma: a cased letter (then case-ignorables) before, and no
// case-ignorables-then-cased-letter after.
bool final_sigma(const std::vector<char32_t>& cps, std::size_t at) {
    bool before = false;
    for (std::size_t k = at; k-- > 0;) {
        if (is_case_ignorable(cps[k])) continue;
        before = is_cased(cps[k]);
        break;
    }
    if (!before) return false;
    for (std::size_t k = at + 1; k < cps.size(); ++k) {
        if (is_case_ignorable(cps[k])) continue;
        return !is_cased(cps[k]);
    }
    return true;
}

} // namespace

bool is_js_space(char32_t cp) noexcept {
    switch (cp) {
    case 0x09: case 0x0A: case 0x0B: case 0x0C: case 0x0D: case 0x20: case 0xA0: case 0x1680:
    case 0x2028: case 0x2029: case 0x202F: case 0x205F: case 0x3000: case 0xFEFF:
        return true;
    default:
        return cp >= 0x2000 && cp <= 0x200A;
    }
}

std::string to_lower_case(std::string_view utf8) {
    if (std::all_of(utf8.begin(), utf8.end(), [](char c) { return static_cast<unsigned char>(c) < 0x80; })) {
        std::string out(utf8);
        for (char& c : out)
            if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + 0x20);
        return out;
    }
    std::vector<char32_t> cps;
    cps.reserve(utf8.size());
    for (std::size_t i = 0; i < utf8.size();) cps.push_back(decode(utf8, i));
    std::string out;
    out.reserve(utf8.size());
    for (std::size_t k = 0; k < cps.size(); ++k) {
        const char32_t cp = cps[k];
        if (cp < 0x80) {
            out += static_cast<char>(cp >= 'A' && cp <= 'Z' ? cp + 0x20 : cp);
            continue;
        }
        if (cp == 0x3A3) {
            encode(final_sigma(cps, k) ? 0x3C2 : 0x3C3, out);
            continue;
        }
        bool done = false;
        for (const auto& multi : kLowerMulti) {
            if (multi.from != cp) continue;
            for (std::size_t n = 0; n < multi.count; ++n) encode(multi.to[n], out);
            done = true;
        }
        if (!done) encode(lower_single(cp), out);
    }
    return out;
}

bool is_letter_or_number(char32_t cp) noexcept { return in_ranges(kLetterRanges, cp) || in_ranges(kNumberRanges, cp); }

std::vector<char32_t> code_points(std::string_view utf8) {
    std::vector<char32_t> cps;
    for (std::size_t i = 0; i < utf8.size();) cps.push_back(decode(utf8, i));
    return cps;
}

std::string trim(std::string_view utf8) {
    std::size_t begin = 0;
    while (begin < utf8.size()) {
        std::size_t next = begin;
        if (!is_js_space(decode(utf8, next))) break;
        begin = next;
    }
    std::size_t end = begin;
    for (std::size_t i = begin; i < utf8.size();) {
        if (!is_js_space(decode(utf8, i))) end = i;
    }
    return std::string(utf8.substr(begin, end - begin));
}

std::string decode_utf8_lossy(std::string_view bytes) {
    // The WHATWG UTF-8 decoder: a bad sequence is replaced by one U+FFFD per maximal subpart.
    std::string out;
    out.reserve(bytes.size());
    const std::string replacement = "\xEF\xBF\xBD";
    std::size_t i = 0;
    while (i < bytes.size()) {
        const auto b0 = static_cast<unsigned char>(bytes[i]);
        if (b0 < 0x80) {
            out += static_cast<char>(b0);
            ++i;
            continue;
        }
        std::size_t needed = 0;
        unsigned char lower = 0x80, upper = 0xBF;
        if (b0 >= 0xC2 && b0 <= 0xDF) needed = 1;
        else if (b0 >= 0xE0 && b0 <= 0xEF) {
            needed = 2;
            if (b0 == 0xE0) lower = 0xA0;
            if (b0 == 0xED) upper = 0x9F;
        } else if (b0 >= 0xF0 && b0 <= 0xF4) {
            needed = 3;
            if (b0 == 0xF0) lower = 0x90;
            if (b0 == 0xF4) upper = 0x8F;
        } else {
            out += replacement;
            ++i;
            continue;
        }
        std::size_t k = 1;
        bool ok = true;
        for (; k <= needed; ++k) {
            if (i + k >= bytes.size()) { ok = false; break; }
            const auto b = static_cast<unsigned char>(bytes[i + k]);
            const unsigned char lo = k == 1 ? lower : 0x80, hi = k == 1 ? upper : 0xBF;
            if (b < lo || b > hi) { ok = false; break; }
        }
        if (ok) {
            out.append(bytes.substr(i, needed + 1));
            i += needed + 1;
        } else {
            out += replacement;
            i += k;  // the lead byte and the continuation bytes that were valid
        }
    }
    return out;
}

std::size_t utf16_length(std::string_view utf8) noexcept {
    std::size_t n = 0;
    for (std::size_t i = 0; i < utf8.size();) n += decode(utf8, i) >= 0x10000 ? 2 : 1;
    return n;
}

std::string node_base64_decode(std::string_view text) {
    std::string out;
    unsigned buffer = 0;
    int bits = 0;
    for (const char c : text) {
        int value = -1;
        if (c >= 'A' && c <= 'Z') value = c - 'A';
        else if (c >= 'a' && c <= 'z') value = c - 'a' + 26;
        else if (c >= '0' && c <= '9') value = c - '0' + 52;
        else if (c == '+' || c == '-') value = 62;
        else if (c == '/' || c == '_') value = 63;
        else if (c == '=') break;
        if (value < 0) continue;
        buffer = (buffer << 6) | static_cast<unsigned>(value);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out.push_back(static_cast<char>((buffer >> bits) & 0xffu));
        }
    }
    return out;
}

} // namespace revisor::js
