// Domain: runtime-execution
#include "worker/process.hpp"

#include "cli/context.hpp"
#include "cli/git.hpp"
#include "common/js_string.hpp"
#include "common/node_path.hpp"
#include "common/node_process.hpp"
#include "lapilli/crypto.hpp"
#include "lapilli/fs.hpp"
#include "lapilli/one_shot.hpp"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <stdexcept>

namespace revisor::worker {
namespace {

namespace stdfs = std::filesystem;

std::string replace_backslashes(std::string text) {
    std::replace(text.begin(), text.end(), '\\', '/');
    return text;
}

std::string portable(const std::string& path) { return replace_backslashes(node_path::resolve({path})); }

bool file_exists(const std::string& path) {
    std::error_code error;
    return stdfs::exists(lapilli::fs::from_utf8(path), error);
}

std::optional<std::string> non_empty(const EnvList& env, std::string_view name) {
    auto value = lapilli::process::env_get(env, name);
    if (!value || value->empty()) return std::nullopt;
    return value;
}

void set_env(EnvList& env, const std::string& name, const std::string& value) {
    for (auto& [key, existing] : env) {
        if (key == name) {
            existing = value;
            return;
        }
    }
    env.emplace_back(name, value);
}

std::string git_config_path_value(const std::string& path) {
    const std::string value = portable(path);
    for (const unsigned char c : value) {
        if (c < 0x20 || c == 0x7f) throw std::invalid_argument("Git trust paths must not contain control characters.");
    }
    std::string escaped;
    for (const char c : value) {
        if (c == '\\') escaped += "\\\\";
        else if (c == '"') escaped += "\\\"";
        else escaped += c;
    }
    return "\"" + escaped + "\"";
}

std::optional<std::string> resolve_user_global_config_path(const EnvList& env, const std::string& trust_config_path) {
    std::optional<std::string> candidate = non_empty(env, "GIT_CONFIG_GLOBAL");
    if (!candidate) {
        const char* const home_name = node_process::is_windows() ? "USERPROFILE" : "HOME";
        if (auto home = non_empty(env, home_name)) candidate = node_path::join({*home, ".gitconfig"});
    }
    if (!candidate || !file_exists(*candidate)) return std::nullopt;
    const std::string portable_candidate = portable(*candidate);
    const std::string portable_trust = portable(trust_config_path);
    if (portable_candidate == portable_trust || portable_candidate.rfind(portable_trust + ".", 0) == 0) return std::nullopt;
    return candidate;
}

std::mutex written_mutex;
std::map<std::string, std::string>& written() {
    static std::map<std::string, std::string> cache;
    return cache;
}

void ensure_trust_config(const std::string& path, const std::string& content) {
    {
        std::lock_guard lock(written_mutex);
        auto found = written().find(path);
        if (found != written().end() && found->second == content) return;
    }
    std::optional<std::string> current;
    try {
        current = lapilli::fs::read_file_or_throw(lapilli::fs::from_utf8(path), 1u << 20);
    } catch (...) {
    }
    if (current != content) {
        const stdfs::path target = lapilli::fs::from_utf8(path);
        stdfs::create_directories(target.parent_path());
        const bool private_modes = !node_process::is_windows();
        if (private_modes) stdfs::permissions(target.parent_path(), stdfs::perms::owner_all, stdfs::perm_options::replace);
        lapilli::fs::write_file(target, content, false);
        if (private_modes) {
            stdfs::permissions(target, stdfs::perms::owner_read | stdfs::perms::owner_write, stdfs::perm_options::replace);
        }
    }
    std::lock_guard lock(written_mutex);
    written()[path] = content;
}

ProcessResult from_lapilli(const lapilli::process::Result& result, const std::string& program) {
    ProcessResult out;
    if (result.spawn_error) {
        out.stderr_text = "spawn " + program + " " + result.spawn_error->errno_name;
        return out;
    }
    out.stdout_text = js::decode_utf8_lossy(result.out);
    out.stderr_text = js::decode_utf8_lossy(result.err);
    if (result.timed_out) {
        out.stderr_text += "\nprocess timed out";
        out.timed_out = true;
        return out;
    }
    if (result.exit_code >= 0) out.exit_code = result.exit_code;
    out.ok = result.exit_code == 0 && !result.cancelled && !result.output_overflow;
    return out;
}

constexpr std::size_t kOutputCap = 512u << 20;

} // namespace

bool is_git_command(const std::string& command) {
    const std::string portable_command = replace_backslashes(command);
    const std::size_t slash = portable_command.rfind('/');
    const std::string name = js::to_lower_case(slash == std::string::npos ? portable_command : portable_command.substr(slash + 1));
    return name == "git" || (node_process::is_windows() && name == "git.exe");
}

std::optional<std::string> resolve_trust_config_path(const EnvList& env) {
    if (auto configured = non_empty(env, "REVISOR_GIT_TRUST_CONFIG")) return configured;
    if (node_process::is_windows()) {
        const auto local = non_empty(env, "LOCALAPPDATA");
        return local ? std::optional(node_path::join({*local, "LUDIARS", "Revisor", "git-trust.gitconfig"})) : std::nullopt;
    }
    const auto home = non_empty(env, "HOME");
    return home ? std::optional(node_path::join({*home, ".config", "revisor", "git-trust.gitconfig"})) : std::nullopt;
}

std::string build_trust_config(const std::optional<std::string>& user_global_config_path,
                               const std::vector<std::string>& safe_directories) {
    std::vector<std::string> lines{"# Generated by Revisor (src/git-trust.mjs). Do not edit by hand."};
    if (user_global_config_path) {
        lines.emplace_back("[include]");
        lines.push_back("\tpath = " + git_config_path_value(*user_global_config_path));
    }
    lines.emplace_back("[safe]");
    std::set<std::string> unique;
    for (const std::string& directory : safe_directories) unique.insert(portable(directory));
    // JS sorts by UTF-16 code units; the paths here are compared byte-wise, which agrees for BMP text.
    for (const std::string& directory : unique) lines.push_back("\tdirectory = " + git_config_path_value(directory));
    lines.emplace_back("");
    std::string text;
    for (std::size_t i = 0; i < lines.size(); ++i) {
        if (i > 0) text += "\n";
        text += lines[i];
    }
    return text;
}

EnvList git_trust_env(const EnvList& env, const std::vector<std::string>& safe_directories) {
    if (safe_directories.empty()) return env;
    const auto base = resolve_trust_config_path(env);
    if (!base) return env;
    const std::string content = build_trust_config(resolve_user_global_config_path(env, *base), safe_directories);
    const std::string path = *base + "." + lapilli::crypto::sha256_hex(content).substr(0, 16);
    try {
        ensure_trust_config(path, content);
    } catch (...) {
        return env;
    }
    EnvList trusted = env;
    set_env(trusted, "GIT_CONFIG_GLOBAL", path);
    return trusted;
}

ProcessResult run_process(const ProcessRequest& request) {
    const EnvList base_env = request.env ? *request.env : lapilli::process::current_environment();
    std::string program = request.command;
    std::vector<std::string> args = request.args;
    EnvList env = base_env;
    if (is_git_command(request.command)) {
        try {
            program = cli::managed_git_program(cli::Env(base_env));
            std::vector<std::string> source_safe_directories;
            for (std::size_t i = 0; i + 1 < request.args.size(); ++i) {
                if (request.args[i] != "-c") continue;
                const std::string& value = request.args[i + 1];
                if (value.rfind("safe.directory=", 0) == 0) source_safe_directories.push_back(value.substr(15));
            }
            env = git_trust_env(base_env, source_safe_directories);
            if (!request.cwd.empty()) {
                args.insert(args.begin(), "safe.directory=" + portable(request.cwd));
                args.insert(args.begin(), "-c");
            }
        } catch (const std::exception& error) {
            ProcessResult failed;
            failed.stderr_text = error.what();
            return failed;
        }
    }
    lapilli::process::Spec spec;
    if (request.one_shot) {
        try {
            lapilli::one_shot::PrepareOptions options;
            options.policy = lapilli::one_shot::Policy::allow_node_entry;
            options.env = env;
            if (!request.cwd.empty()) {
                auto lookup = lapilli::one_shot::system_lookup(env);
                lookup.cwd = request.cwd;
                options.lookup = lookup;
            }
            const lapilli::one_shot::Launch launch = lapilli::one_shot::prepare(program, args, options);
            program = launch.file;
            args = launch.args;
            env = launch.env;
        } catch (const std::exception& error) {
            ProcessResult failed;
            failed.stderr_text = error.what();
            return failed;
        }
    }
    spec.argv.push_back(program);
    spec.argv.insert(spec.argv.end(), args.begin(), args.end());
    if (!request.cwd.empty()) spec.cwd = lapilli::fs::from_utf8(request.cwd);
    spec.env_mode = lapilli::process::EnvMode::replace;
    spec.env = env;
    spec.timeout = request.timeout;
    spec.max_stdout = kOutputCap;
    spec.max_stderr = kOutputCap;
    if (!request.stdin_data.empty()) spec.stdin_data = request.stdin_data;
    return from_lapilli(lapilli::process::run(spec), program);
}

ProcessResult run_named_cli(const std::string& name, const std::vector<std::string>& args, const std::string& cwd,
                            const std::string& stdin_data, std::chrono::milliseconds timeout,
                            const std::optional<EnvList>& env) {
    const auto has = [&](std::string_view flag) { return std::find(args.begin(), args.end(), flag) != args.end(); };
    ProcessRequest request;
    request.cwd = cwd;
    request.stdin_data = stdin_data;
    request.timeout = timeout;
    request.env = env;
    if ((name == "claude" && (has("-p") || has("--print"))) || (name == "codex" && has("exec"))) {
        request.command = name;
        request.args = args;
        request.one_shot = true;
        return run_process(request);
    }
    if (node_process::is_windows()) {
        request.command = lapilli::process::env_get(lapilli::process::current_environment(), "ComSpec").value_or("cmd.exe");
        request.args = {"/d", "/s", "/c", name};
        request.args.insert(request.args.end(), args.begin(), args.end());
    } else {
        request.command = name;
        request.args = args;
    }
    return run_process(request);
}

lapilli::Json process_result_json(const ProcessResult& result) {
    lapilli::Json out = lapilli::Json::object();
    out["ok"] = result.ok;
    out["stdout"] = result.stdout_text;
    out["stderr"] = result.stderr_text;
    out["exitCode"] = result.exit_code ? lapilli::Json(*result.exit_code) : lapilli::Json(nullptr);
    if (result.timed_out) out["timedOut"] = true;
    return out;
}

} // namespace revisor::worker
