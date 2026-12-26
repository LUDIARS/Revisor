// Domain: managed-git-runtime
// git(cwd, args) of src/workspace.mjs for the CLI: the managed Git invocation of
// src/git-runtime.mjs (`-c safe.directory=<cwd>`; on Windows the Revisor-managed Git for Windows),
// stdout trimmed, and a failure as `git <subcommand> failed: <stderr or stdout>` with its exit code.
#pragma once

#include "cli/context.hpp"

#include <chrono>
#include <optional>
#include <string>

namespace revisor::cli {

class GitError : public CliError {
public:
    GitError(const std::string& message, std::optional<int> exit_code) : CliError(message), exit_code_(exit_code) {}
    /** The exit status (nullopt when git never ran or was killed). */
    [[nodiscard]] std::optional<int> exit_code() const noexcept { return exit_code_; }

private:
    std::optional<int> exit_code_;
};

struct GitRun {
    bool ok = false;
    std::string stdout_text;
    std::string stderr_text;
    std::optional<int> exit_code;
};

/** managedGitInvocation's program: REVISOR_GIT_BIN or "git"; on Windows the Revisor-managed Git for Windows
 *  (REVISOR_GIT_ROOT or %LOCALAPPDATA%\\LUDIARS\\Revisor\\git). Throws CliError with the Node wording. */
std::string managed_git_program(const Env& env);

/** runProcess({ command: "git", args, cwd, stdin, env }) without throwing. */
GitRun run_git(const std::string& cwd, const Args& args, std::chrono::milliseconds timeout = std::chrono::minutes(2),
               const std::optional<std::string>& stdin_data = std::nullopt,
               const lapilli::process::EnvList* extra_env = nullptr,
               const std::vector<std::string>* env_remove = nullptr);
/** git(cwd, args): trimmed stdout, or GitError. */
std::string git(const std::string& cwd, const Args& args, std::chrono::milliseconds timeout = std::chrono::minutes(2));

/** assertSafeRef / assertSafeSha of src/workspace.mjs (Error with the same wording). */
void assert_safe_ref(const std::string& value, const std::string& label);
void assert_safe_sha(const Json* value, const std::string& label);

} // namespace revisor::cli
