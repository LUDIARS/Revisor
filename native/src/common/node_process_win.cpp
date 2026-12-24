// Domain: node-semantics
// @spec SPEC-NATIVE-NODE-PROCESS
#include "common/node_process.hpp"

#include "common/win32_text.hpp"

#include "lapilli/fs.hpp"

#include <cstdlib>
#include <filesystem>

#include <process.h>
#include <windows.h>

namespace revisor::node_process {

const char* platform() { return "win32"; }

bool is_windows() { return true; }

long long pid() { return _getpid(); }

bool is_gone(long long id) {
    if (id == pid() || id <= 0) return false;
    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, static_cast<DWORD>(id));
    if (process == nullptr) return GetLastError() == ERROR_INVALID_PARAMETER;
    DWORD code = 0;
    const bool running = GetExitCodeProcess(process, &code) && code == STILL_ACTIVE;
    CloseHandle(process);
    return !running;
}

std::string exec_path() {
    std::wstring buffer(32768, L'\0');
    const DWORD size = GetModuleFileNameW(nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
    buffer.resize(size);
    return lapilli::fs::to_utf8(std::filesystem::path(buffer));
}

std::string account_home_directory() { return ""; }

void set_variable(const std::string& name, const std::optional<std::string>& value) {
    // Both copies: the C runtime's own (getenv) and the one child processes inherit.
    const std::wstring wide_name = win32_text::widen(name);
    if (value) {
        const std::wstring wide_value = win32_text::widen(*value);
        SetEnvironmentVariableW(wide_name.c_str(), wide_value.c_str());
        _wputenv_s(wide_name.c_str(), wide_value.c_str());
    } else {
        SetEnvironmentVariableW(wide_name.c_str(), nullptr);
        _wputenv_s(wide_name.c_str(), L"");
    }
}

} // namespace revisor::node_process
