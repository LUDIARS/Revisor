// Domain: test-support
// @spec SPEC-NATIVE-FUZZ
// What the fuzz entries share.
//
// The ported functions refuse bad input the way the Node ones do: they throw a small, named set of
// errors, which the caller turns into an answer. refuses() lets exactly the named errors pass.
// Everything else (a JSON type error, std::out_of_range, std::bad_alloc ...) leaves the entry and
// counts as a crash.
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <string_view>

namespace revisor::fuzz {

inline std::string text_of(const std::uint8_t* data, std::size_t size) {
    return size == 0 ? std::string() : std::string(data, data + size);
}

/** Cuts the first line off `rest` (without its "\n"). */
inline std::string_view take_line(std::string_view& rest) {
    const std::size_t end = rest.find('\n');
    const std::string_view line = rest.substr(0, end);
    rest = end == std::string_view::npos ? std::string_view() : rest.substr(end + 1);
    return line;
}

/** A property every input must keep. */
inline void require(bool holds, const char* what) {
    if (holds) return;
    std::fprintf(stderr, "fuzz: broken property: %s\n", what);
    std::abort();
}

/** Runs `call`; true when it ended in one of the errors it is documented to refuse input with. */
template <typename Error, typename... More, typename Call>
bool refuses(Call&& call) {
    try {
        if constexpr (sizeof...(More) > 0) return refuses<More...>(call);
        else call();
        return false;
    } catch (const Error&) {
        return true;
    }
}

} // namespace revisor::fuzz
