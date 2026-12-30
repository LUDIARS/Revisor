// Domain: node-semantics
// @spec SPEC-NATIVE-NODE-PROCESS
#include "common/win32_text.hpp"

#include "common/numbers.hpp"

#include <cstddef>

#include <windows.h>

namespace revisor::win32_text {

std::wstring widen(std::string_view utf8) {
    if (utf8.empty()) return {};
    const int length = js::narrow<int>(utf8.size());
    const int size = MultiByteToWideChar(CP_UTF8, 0, utf8.data(), length, nullptr, 0);
    std::wstring out(static_cast<std::size_t>(size), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, utf8.data(), length, out.data(), size);
    return out;
}

std::string to_utf8(std::wstring_view utf16) {
    if (utf16.empty()) return {};
    const int length = js::narrow<int>(utf16.size());
    const int size = WideCharToMultiByte(CP_UTF8, 0, utf16.data(), length, nullptr, 0, nullptr, nullptr);
    std::string out(static_cast<std::size_t>(size), '\0');
    WideCharToMultiByte(CP_UTF8, 0, utf16.data(), length, out.data(), size, nullptr, nullptr);
    return out;
}

} // namespace revisor::win32_text
