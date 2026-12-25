// Domain: review-plan
#include "worker/codex_runtime.hpp"

#include "common/js_ops.hpp"
#include "common/js_string.hpp"
#include "common/js_value.hpp"
#include "common/node_path.hpp"
#include "common/node_process.hpp"
#include "lapilli/one_shot.hpp"
#include "worker/registered_checks.hpp"
#include "worker/support.hpp"

#include <stdexcept>

namespace revisor::worker {

using namespace detail;

namespace {

namespace one_shot = lapilli::one_shot;

[[noreturn]] void revisor_error(const std::string& message) { throw js::ThrownError("RevisorError", message); }

bool has_line_terminator(std::string_view text) {
    if (text.find('\n') != std::string_view::npos || text.find('\r') != std::string_view::npos) return true;
    return text.find("\xE2\x80\xA8") != std::string_view::npos || text.find("\xE2\x80\xA9") != std::string_view::npos;
}

const std::string kRuntimeEnv = "REVISOR_CODEX_RUNTIME";
const std::string kSandboxEnv = "REVISOR_CODEX_SANDBOX";

std::string trimmed_env(const EnvList& env, std::string_view key) {
    auto value = env_value(env, key);
    return value ? js::trim(*value) : std::string();
}

} // namespace

Json codex_runtime_config(const EnvList& env) {
    std::string runtime = trimmed_env(env, kRuntimeEnv);
    if (runtime.empty()) runtime = "native";
    if (runtime != "native" && runtime != "wsl")
        revisor_error("invalid " + kRuntimeEnv + ": '" + runtime + "' (must be native or wsl).");
    const auto or_default = [&](std::string_view key, const std::string& fallback) {
        const std::string value = trimmed_env(env, key);
        return value.empty() ? fallback : value;
    };
    Json out = Json::object();
    out["runtime"] = runtime;
    out["distro"] = or_default("REVISOR_CODEX_WSL_DISTRO", "Ubuntu");
    out["user"] = or_default("REVISOR_CODEX_WSL_USER", "ubuntu");
    out["binary"] = or_default("REVISOR_CODEX_WSL_BINARY", "$HOME/.local/bin/codex");
    return out;
}

std::string codex_sandbox_mode(const EnvList& env) {
    std::string mode = trimmed_env(env, kSandboxEnv);
    if (mode.empty()) mode = "sandboxed";
    if (mode != "sandboxed" && mode != "danger-full-access")
        revisor_error("invalid " + kSandboxEnv + ": '" + mode + "' (must be sandboxed or danger-full-access).");
    return mode;
}

std::vector<std::string> codex_sandbox_args(bool read_only, const EnvList& env, const std::string& platform) {
    if (codex_sandbox_mode(env) == "danger-full-access") {
        if ((platform.empty() ? node_process::platform() : platform) != "win32")
            revisor_error(kSandboxEnv +
                          "=danger-full-access is only supported on Windows hosts affected by the native sandbox leak.");
        if (codex_runtime_config(env)["runtime"] != "native")
            revisor_error(kSandboxEnv + "=danger-full-access requires " + kRuntimeEnv + "=native.");
        return {"--sandbox", "danger-full-access"};
    }
    return {"--sandbox", read_only ? "read-only" : "workspace-write"};
}

std::string windows_path_to_wsl_path(const std::string& windows_path) {
    const bool drive = windows_path.size() >= 3 &&
                       ((windows_path[0] >= 'A' && windows_path[0] <= 'Z') || (windows_path[0] >= 'a' && windows_path[0] <= 'z')) &&
                       windows_path[1] == ':' && (windows_path[2] == '\\' || windows_path[2] == '/');
    if (!drive || has_line_terminator(windows_path.substr(3)))
        revisor_error("unsupported path for WSL conversion (expected an absolute drive path like 'E:\\\\work'): " +
                      windows_path);
    const char letter = static_cast<char>(windows_path[0] | 0x20);
    std::vector<std::string> segments;
    std::string current;
    for (std::size_t i = 3; i <= windows_path.size(); ++i) {
        if (i == windows_path.size() || windows_path[i] == '\\' || windows_path[i] == '/') {
            if (!current.empty()) segments.push_back(current);
            current.clear();
        } else {
            current += windows_path[i];
        }
    }
    const std::string rest = join_words(segments, "/");
    return rest.empty() ? std::string("/mnt/") + letter : std::string("/mnt/") + letter + "/" + rest;
}

std::string posix_shell_quote(const std::string& value) {
    if (value.find('\0') != std::string::npos || value.find('\r') != std::string::npos ||
        value.find('\n') != std::string::npos)
        revisor_error("unsafe control character in a value passed to the WSL shell.");
    std::string out = "'";
    for (char c : value) out += c == '\'' ? std::string("'\\''") : std::string(1, c);
    return out + "'";
}

std::string quote_wsl_binary(const std::string& binary) {
    for (const std::string prefix : {"${HOME}", "$HOME", "~"}) {
        if (binary.compare(0, prefix.size(), prefix) != 0) continue;
        const std::string rest = binary.substr(prefix.size());
        if (rest.empty()) return "\"$HOME\"";
        if (rest[0] != '/' || has_line_terminator(rest)) continue;
        return "\"$HOME\"" + posix_shell_quote(rest);
    }
    return posix_shell_quote(binary);
}

EnvList wsl_launcher_env(const EnvList& env) {
    EnvList launcher;
    for (const char* key : {"PATH", "Path", "SystemRoot", "SystemDrive", "windir", "ComSpec"})
        if (auto value = env_value(env, key)) launcher.emplace_back(key, *value);
    launcher.emplace_back("WSLENV", "");
    return launcher;
}

std::vector<std::string> build_wsl_codex_args(const std::vector<std::string>& args, const std::string& cwd,
                                              const Json& config, const std::string& shared_cli_path) {
    const std::string shared = shared_cli_path.empty()
                                   ? node_path::join({node_root(), "lib", "lapilli", "packages", "one-shot", "src", "cli.js"})
                                   : shared_cli_path;
    const bool drive = shared.size() >= 2 && ((shared[0] | 0x20) >= 'a' && (shared[0] | 0x20) <= 'z') && shared[1] == ':';
    const std::string library = drive ? windows_path_to_wsl_path(shared) : shared;
    std::vector<std::string> parts{"cd " + posix_shell_quote(windows_path_to_wsl_path(cwd)) + " &&", "exec node",
                                   posix_shell_quote(library), quote_wsl_binary(js::to_string(member(&config, "binary")))};
    for (const std::string& arg : args) parts.push_back(posix_shell_quote(arg));
    return {"-d", js::to_string(member(&config, "distro")), "-u", js::to_string(member(&config, "user")),
            "--", "bash", "-lc", join_words(parts, " ")};
}

std::vector<std::string> resolve_wsl_model_args(const std::vector<std::string>& args, const EnvList& env) {
    std::vector<std::string> result = args;
    for (std::size_t i = 0; i < args.size(); ++i)
        if (args[i] == "--model" || args[i] == "-m") {
            if (i + 1 >= args.size() || args[i + 1].empty()) throw std::runtime_error("Missing model argument");
            result[i + 1] = one_shot::resolve_model(args[i + 1], one_shot::Provider::codex, env);
            return result;
        }
    for (std::size_t i = 0; i < args.size(); ++i)
        if (args[i].rfind("--model=", 0) == 0) {
            result[i] = "--model=" + one_shot::resolve_model(args[i].substr(8), one_shot::Provider::codex, env);
            return result;
        }
    std::size_t exec = 0;
    for (std::size_t i = 0; i < args.size(); ++i)
        if (args[i] == "exec") {
            exec = i + 1;
            break;
        }
    result.insert(result.begin() + static_cast<std::ptrdiff_t>(exec),
                  {"--model", one_shot::resolve_model(std::string("sol"), one_shot::Provider::codex, env)});
    return result;
}

Json run_codex_aware_cli(const std::string& name, const std::vector<std::string>& args, const std::string& cwd,
                         const std::string& stdin_data, long long timeout_ms, const std::optional<EnvList>& env_option,
                         const std::string& platform_option) {
    const EnvList env = env_option ? *env_option : process_env();
    const Json config = codex_runtime_config(env);
    if (name != "codex" || config["runtime"] != "wsl")
        return process_result_json(run_named_cli(name, args, cwd, stdin_data, std::chrono::milliseconds(timeout_ms), env));
    const std::string platform = platform_option.empty() ? node_process::platform() : platform_option;
    if (platform != "win32")
        revisor_error(kRuntimeEnv + "=wsl requires a Windows host (wsl.exe), but the platform is '" + platform + "'.");
    std::vector<std::string> resolved;
    try {
        resolved = resolve_wsl_model_args(args, env);
    } catch (const std::exception& error) {
        Json out = Json::object();
        out["ok"] = false;
        out["stdout"] = "";
        out["stderr"] = error.what();
        out["exitCode"] = nullptr;
        return out;
    }
    ProcessRequest request;
    request.command = "wsl.exe";
    request.args = build_wsl_codex_args(resolved, cwd, config);
    request.cwd = cwd;
    request.stdin_data = stdin_data;
    request.timeout = std::chrono::milliseconds(timeout_ms);
    request.env = wsl_launcher_env(env);
    return process_result_json(run_process(request));
}

} // namespace revisor::worker
