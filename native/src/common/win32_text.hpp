// Domain: node-semantics
// @spec SPEC-NATIVE-NODE-PROCESS
// UTF-8 and the UTF-16 text the Win32 API takes. Built on Windows only.
#pragma once

#include <string>
#include <string_view>

namespace revisor::win32_text {

/** UTF-16 of `utf8`; bytes that are not UTF-8 become U+FFFD. */
std::wstring widen(std::string_view utf8);

/** UTF-8 of `utf16`; a lone surrogate becomes U+FFFD. */
std::string to_utf8(std::wstring_view utf16);

} // namespace revisor::win32_text
