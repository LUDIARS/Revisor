// Domain: node-semantics
// node:path for the platform the binary runs on (posix, or win32 on Windows), on UTF-8 strings.
// The CLI prints and compares paths the way the Node version does, so the separators, the
// collapsing of `.` / `..` and the trailing-slash rules follow Node's own implementation.
#pragma once

#include <string>
#include <string_view>
#include <vector>

namespace revisor::node_path {

namespace posix {
std::string normalize(std::string_view path);
std::string join(const std::vector<std::string>& parts);
std::string resolve(const std::vector<std::string>& parts, std::string_view cwd);
std::string dirname(std::string_view path);
std::string basename(std::string_view path);
bool is_absolute(std::string_view path);
} // namespace posix

namespace win32 {
std::string normalize(std::string_view path);
std::string join(const std::vector<std::string>& parts);
std::string resolve(const std::vector<std::string>& parts, std::string_view cwd);
std::string dirname(std::string_view path);
std::string basename(std::string_view path);
bool is_absolute(std::string_view path);
} // namespace win32

/** The separator node:path uses here. */
char separator();
std::string normalize(std::string_view path);
std::string join(const std::vector<std::string>& parts);
/** path.resolve against the current directory of this process. */
std::string resolve(const std::vector<std::string>& parts);
std::string dirname(std::string_view path);
/** path.basename(path) (no extension argument). */
std::string basename(std::string_view path);
bool is_absolute(std::string_view path);
/** process.cwd() as UTF-8. */
std::string cwd();

} // namespace revisor::node_path
