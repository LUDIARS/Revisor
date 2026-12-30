// Domain: node-semantics
// @spec SPEC-NATIVE-NODE-NUMBERS
// char and unsigned char views of the same bytes, for the C APIs that take the latter.
#pragma once

#include <string>
#include <string_view>

namespace revisor::js {

inline const unsigned char* as_bytes(std::string_view text) {
    return reinterpret_cast<const unsigned char*>(text.data()); // NOLINT(cppcoreguidelines-pro-type-reinterpret-cast): char と unsigned char の相互変換 (§C2.5)
}

inline unsigned char* as_writable_bytes(std::string& text) {
    return reinterpret_cast<unsigned char*>(text.data()); // NOLINT(cppcoreguidelines-pro-type-reinterpret-cast): char と unsigned char の相互変換 (§C2.5)
}

/** `bytes` may be null. */
inline const char* as_chars(const unsigned char* bytes) {
    return reinterpret_cast<const char*>(bytes); // NOLINT(cppcoreguidelines-pro-type-reinterpret-cast): char と unsigned char の相互変換 (§C2.5)
}

} // namespace revisor::js
