// Domain: review-queue-scheduling
#include "worker/worker_spawn.hpp"

#include "common/win32_text.hpp"

#include "lapilli/fs.hpp"

#include <algorithm>
#include <cwchar>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include <windows.h>

namespace revisor::worker {
namespace {

/** One argument quoted the way CommandLineToArgvW reads it back. */
void append_quoted(std::wstring& line, const std::wstring& arg) {
    if (!line.empty()) line += L' ';
    if (!arg.empty() && arg.find_first_of(L" \t\n\v\"") == std::wstring::npos) {
        line += arg;
        return;
    }
    line += L'"';
    std::size_t backslashes = 0;
    for (const wchar_t c : arg) {
        if (c == L'\\') {
            ++backslashes;
            continue;
        }
        if (c == L'"') line.append(backslashes * 2 + 1, L'\\');
        else line.append(backslashes, L'\\');
        backslashes = 0;
        line += c;
    }
    line.append(backslashes * 2, L'\\');
    line += L'"';
}

struct WindowsChild {
    HANDLE process = nullptr;
    std::mutex mutex;
    ~WindowsChild() {
        if (process != nullptr) CloseHandle(process);
    }
};

} // namespace

SpawnedWorker spawn_detached(const WorkerSpawnRequest& request) {
    std::wstring command;
    append_quoted(command, win32_text::widen(request.executable));
    for (const std::string& arg : request.args) append_quoted(command, win32_text::widen(arg));

    std::vector<std::pair<std::wstring, std::wstring>> entries;
    for (const auto& entry : request.env) entries.emplace_back(win32_text::widen(entry.first), win32_text::widen(entry.second));
    std::sort(entries.begin(), entries.end(), [](const auto& left, const auto& right) {
        return _wcsicmp(left.first.c_str(), right.first.c_str()) < 0;
    });
    std::wstring block;
    for (const auto& entry : entries) {
        block += entry.first + L"=" + entry.second;
        block += L'\0';
    }
    block += L'\0';
    if (entries.empty()) block += L'\0';

    SECURITY_ATTRIBUTES inherit{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
    HANDLE null_in = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &inherit, OPEN_EXISTING,
                                 FILE_ATTRIBUTE_NORMAL, nullptr);
    HANDLE out = INVALID_HANDLE_VALUE;
    if (!request.log_path.empty()) {
        out = CreateFileW(win32_text::widen(request.log_path).c_str(), FILE_APPEND_DATA | SYNCHRONIZE,
                          FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, &inherit, OPEN_ALWAYS,
                          FILE_ATTRIBUTE_NORMAL, nullptr);
    }
    if (out == INVALID_HANDLE_VALUE) {
        out = CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &inherit, OPEN_EXISTING,
                          FILE_ATTRIBUTE_NORMAL, nullptr);
    }
    struct Handles {
        HANDLE in;
        HANDLE out;
        ~Handles() {
            if (in != INVALID_HANDLE_VALUE) CloseHandle(in);
            if (out != INVALID_HANDLE_VALUE) CloseHandle(out);
        }
    } handles{null_in, out};

    // Pass on only the two standard handles, not every inheritable handle of the server.
    std::vector<HANDLE> inherited;
    if (null_in != INVALID_HANDLE_VALUE) inherited.push_back(null_in);
    if (out != INVALID_HANDLE_VALUE) inherited.push_back(out);
    SIZE_T attribute_size = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &attribute_size);
    std::vector<unsigned char> attribute_buffer(attribute_size);
    auto* attributes = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attribute_buffer.data()); // NOLINT(cppcoreguidelines-pro-type-reinterpret-cast): 大きさを Win32 に聞いて確保した領域を渡す (§C2.5)
    if (!InitializeProcThreadAttributeList(attributes, 1, 0, &attribute_size))
        throw std::system_error(static_cast<int>(GetLastError()), std::system_category(), "spawn " + request.executable);
    struct AttributeList {
        LPPROC_THREAD_ATTRIBUTE_LIST list;
        ~AttributeList() { DeleteProcThreadAttributeList(list); }
    } attribute_guard{attributes};
    if (!inherited.empty()
        && !UpdateProcThreadAttribute(attributes, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherited.data(),
                                      inherited.size() * sizeof(HANDLE), nullptr, nullptr)) {
        throw std::system_error(static_cast<int>(GetLastError()), std::system_category(), "spawn " + request.executable);
    }

    STARTUPINFOEXW startup{};
    startup.StartupInfo.cb = sizeof startup;
    startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    startup.StartupInfo.wShowWindow = SW_HIDE;
    startup.StartupInfo.hStdInput = null_in;
    startup.StartupInfo.hStdOutput = out;
    startup.StartupInfo.hStdError = out;
    startup.lpAttributeList = attributes;

    PROCESS_INFORMATION info{};
    const std::wstring cwd = win32_text::widen(request.cwd);
    const DWORD flags =
        DETACHED_PROCESS | CREATE_NEW_PROCESS_GROUP | CREATE_UNICODE_ENVIRONMENT | EXTENDED_STARTUPINFO_PRESENT;
    if (!CreateProcessW(nullptr, command.data(), nullptr, nullptr, TRUE, flags, block.data(),
                        cwd.empty() ? nullptr : cwd.c_str(), &startup.StartupInfo, &info)) {
        throw std::system_error(static_cast<int>(GetLastError()), std::system_category(), "spawn " + request.executable);
    }
    CloseHandle(info.hThread);
    auto child = std::make_shared<WindowsChild>();
    child->process = info.hProcess;
    SpawnedWorker spawned;
    spawned.pid = static_cast<long long>(info.dwProcessId);
    spawned.exited = [child](std::string& how) {
        std::lock_guard<std::mutex> guard(child->mutex);
        if (child->process == nullptr || WaitForSingleObject(child->process, 0) != WAIT_OBJECT_0) return false;
        DWORD code = 0;
        GetExitCodeProcess(child->process, &code);
        how = std::to_string(code);
        return true;
    };
    spawned.kill = [child] {
        std::lock_guard<std::mutex> guard(child->mutex);
        if (child->process != nullptr) TerminateProcess(child->process, 1);
    };
    spawned.release = [child] {
        std::lock_guard<std::mutex> guard(child->mutex);
        if (child->process != nullptr) CloseHandle(child->process);
        child->process = nullptr;
    };
    return spawned;
}

bool open_private_log(const std::string& path) {
    const std::ofstream probe(lapilli::fs::from_utf8(path), std::ios::binary | std::ios::app);
    return static_cast<bool>(probe);
}

} // namespace revisor::worker
