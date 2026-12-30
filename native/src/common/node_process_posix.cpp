// Domain: node-semantics
// @spec SPEC-NATIVE-NODE-PROCESS
#include "common/node_process.hpp"

#include "lapilli/fs.hpp"

#include <cerrno>
#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <limits>
#include <system_error>

#include <pwd.h>
#include <sys/types.h>
#include <unistd.h>

#ifdef __APPLE__
#include <cstdint>
#include <mach-o/dyld.h>
#endif

namespace revisor::node_process {

bool is_windows() { return false; }

long long pid() { return static_cast<long long>(::getpid()); }

bool is_gone(long long id) {
    if (id == pid()) return false;
    constexpr long long kMax = std::numeric_limits<int>::max();
    if (id > kMax || id < -kMax) return true;
    if (::kill(static_cast<pid_t>(id), 0) == 0) return false;
    return errno == ESRCH;
}

std::string account_home_directory() {
    const passwd* entry = ::getpwuid(::getuid());
    return entry != nullptr && entry->pw_dir != nullptr ? entry->pw_dir : "";
}

void set_variable(const std::string& name, const std::optional<std::string>& value) {
    if (value) ::setenv(name.c_str(), value->c_str(), 1);
    else ::unsetenv(name.c_str());
}

#if defined(__APPLE__)
const char* platform() { return "darwin"; }

std::string exec_path() {
    std::uint32_t size = 0;
    _NSGetExecutablePath(nullptr, &size);
    std::string buffer(size, '\0');
    if (_NSGetExecutablePath(buffer.data(), &size) != 0) return "";
    std::error_code code;
    const std::filesystem::path path = std::filesystem::weakly_canonical(std::filesystem::path(buffer.c_str()), code);
    return code ? std::string() : lapilli::fs::to_utf8(path);
}
#elif defined(__linux__)
const char* platform() { return "linux"; }

std::string exec_path() {
    std::error_code code;
    const std::filesystem::path path = std::filesystem::read_symlink("/proc/self/exe", code);
    return code ? std::string() : lapilli::fs::to_utf8(path);
}
#else
#error "Revisor runs on Windows, macOS and Linux only."
#endif

} // namespace revisor::node_process
