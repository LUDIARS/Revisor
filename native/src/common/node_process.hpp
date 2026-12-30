// Domain: node-semantics
// @spec SPEC-NATIVE-NODE-PROCESS
// What Node's process and os objects tell about this process and this machine, plus the one
// question process.kill(pid, 0) answers. The platform files hold everything that differs.
#pragma once

#include <optional>
#include <string>

namespace revisor::node_process {

/** process.platform: "win32", "darwin" or "linux". */
const char* platform();
bool is_windows();

/** process.pid. */
long long pid();

/** Whether no process runs under `id`; a process this one may not look at counts as running. */
bool is_gone(long long id);

/** process.execPath, or "" when the system does not tell. */
std::string exec_path();

/** The home directory of the account itself (os.homedir() without HOME); "" on Windows or when unknown. */
std::string account_home_directory();

/** process.env[name] = value; nullopt deletes it. */
void set_variable(const std::string& name, const std::optional<std::string>& value);

} // namespace revisor::node_process
