// Domain: runtime-execution
// The external process boundary of the review worker: runProcess / runNamedCli of src/process.mjs,
// the managed Git invocation of src/git-runtime.mjs and the trust config of src/git-trust.mjs.
// Calls block (one review job runs its children one after another, as the Node worker awaits them).
#pragma once

#include "lapilli/json.hpp"
#include "lapilli/process.hpp"

#include <chrono>
#include <optional>
#include <string>
#include <vector>

namespace revisor::worker {

using EnvList = lapilli::process::EnvList;

struct ProcessRequest {
    std::string command;
    std::vector<std::string> args;
    /** Empty: this process's working directory. */
    std::string cwd;
    /** Written to stdin when non-empty; otherwise stdin is not opened. */
    std::string stdin_data;
    std::chrono::milliseconds timeout{std::chrono::minutes(10)};
    /** The child's whole environment (unset: this process's). */
    std::optional<EnvList> env;
    /** Launch through the one-shot boundary (claude -p / codex exec). */
    bool one_shot = false;
};

struct ProcessResult {
    bool ok = false;
    std::string stdout_text;
    std::string stderr_text;
    /** nullopt: never started, killed or timed out (Node's exitCode null). */
    std::optional<int> exit_code;
    bool timed_out = false;
};

/** runProcess: never throws for the child's own failures. */
ProcessResult run_process(const ProcessRequest& request);

/** runNamedCli({ name, args, cwd, stdin, timeoutMs, env }). */
ProcessResult run_named_cli(const std::string& name, const std::vector<std::string>& args, const std::string& cwd,
                            const std::string& stdin_data, std::chrono::milliseconds timeout,
                            const std::optional<EnvList>& env = std::nullopt);

/** isGitCommand(command): the file name is git (git.exe on Windows). */
bool is_git_command(const std::string& command);

// src/git-trust.mjs

/** resolveTrustConfigPath: REVISOR_GIT_TRUST_CONFIG, else the platform location; nullopt when neither base exists. */
std::optional<std::string> resolve_trust_config_path(const EnvList& env);
/** buildTrustConfig(userGlobalConfigPath, safeDirectories). Throws std::invalid_argument for control characters. */
std::string build_trust_config(const std::optional<std::string>& user_global_config_path,
                               const std::vector<std::string>& safe_directories);
/** gitTrustEnv({ env, safeDirectories }): env with GIT_CONFIG_GLOBAL at the scoped trust file (or env unchanged). */
EnvList git_trust_env(const EnvList& env, const std::vector<std::string>& safe_directories);

/** A ProcessResult as the object Node's runProcess resolves with. */
lapilli::Json process_result_json(const ProcessResult& result);

} // namespace revisor::worker
