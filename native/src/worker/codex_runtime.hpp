// Domain: review-plan
// Where codex runs (this system or WSL) and how it is started: src/codex-runtime.mjs.
#pragma once

#include "lapilli/json.hpp"
#include "worker/process.hpp"

#include <optional>
#include <string>
#include <vector>

namespace revisor::worker {

using lapilli::Json;

/** codexRuntimeConfig(env) → { runtime, distro, user, binary }. */
Json codex_runtime_config(const EnvList& env);
std::string codex_sandbox_mode(const EnvList& env);
std::vector<std::string> codex_sandbox_args(bool read_only, const EnvList& env, const std::string& platform);
std::string windows_path_to_wsl_path(const std::string& windows_path);
std::string quote_wsl_binary(const std::string& binary);
std::string posix_shell_quote(const std::string& value);
EnvList wsl_launcher_env(const EnvList& env);
/** buildWslCodexArgs({ args, cwd, config, sharedCliPath }); an empty sharedCliPath is the Lapilli one-shot cli.js. */
std::vector<std::string> build_wsl_codex_args(const std::vector<std::string>& args, const std::string& cwd,
                                              const Json& config, const std::string& shared_cli_path = "");
std::vector<std::string> resolve_wsl_model_args(const std::vector<std::string>& args, const EnvList& env);
/** runCodexAwareCli({ name, args, cwd, stdin, timeoutMs, env }, { platform }). */
Json run_codex_aware_cli(const std::string& name, const std::vector<std::string>& args, const std::string& cwd,
                         const std::string& stdin_data, long long timeout_ms, const std::optional<EnvList>& env,
                         const std::string& platform = "");

} // namespace revisor::worker
