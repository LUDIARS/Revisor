// Domain: remote-publication
#include "cli/push_guard_install.hpp"

#include "cli/context.hpp"
#include "cli/git.hpp"
#include "common/js_string.hpp"
#include "common/node_path.hpp"

#include "lapilli/fs.hpp"

#include <filesystem>
#include <regex>
#include <system_error>
#include <vector>

#ifndef _WIN32
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace revisor::cli {
namespace {

namespace fs = std::filesystem;

std::string resolve(const std::string& base, const std::string& path) { return node_path::resolve({base, path}); }
std::string resolve(const std::string& path) { return node_path::resolve({path}); }
std::string lower(const std::string& text) { return js::to_lower_case(text); }

/** gitEnvironment(): the process environment without the GIT_CONFIG_COUNT / KEY_n / VALUE_n injections. */
std::vector<std::string> injected_git_config() {
    static const std::regex numbered("^GIT_CONFIG_(?:KEY|VALUE)_\\d+$");
    std::vector<std::string> names;
    const Env process_env = Env::current();
    for (const auto& [name, value] : process_env.list()) {
        (void)value;
        if (name == "GIT_CONFIG_COUNT" || std::regex_match(name, numbered)) names.push_back(name);
    }
    return names;
}

/** unconfiguredGit: git without the injected configuration; GitError carries the exit code. */
std::string unconfigured_git(const std::string& repo_path, const Args& args) {
    const std::vector<std::string> remove = injected_git_config();
    const GitRun run = run_git(repo_path, args, std::chrono::minutes(2), std::nullopt, nullptr, &remove);
    if (!run.ok) {
        const std::string err = js::trim(run.stderr_text);
        throw GitError("git " + args.front() + " failed: " + (err.empty() ? js::trim(run.stdout_text) : err),
                       run.exit_code);
    }
    return js::trim(run.stdout_text);
}

std::string os_tmpdir() {
    std::error_code code;
    const fs::path path = fs::temp_directory_path(code);
    std::string text = code ? std::string("/tmp") : lapilli::fs::to_utf8(path);
    while (text.size() > 1 && (text.back() == '/' || text.back() == '\\')) text.pop_back();
    return text;
}

bool unsafe_original_hook_directory(const std::string& directory, const std::string& common_directory) {
    const std::string normalized = lower(resolve(directory));
    const std::string own = lower(resolve(common_directory));
    if (normalized == own || normalized.rfind(own + node_path::separator(), 0) == 0) return false;
    return normalized.rfind(lower(resolve(os_tmpdir())), 0) == 0
        || normalized.find("concordia-session-hooks") != std::string::npos;
}

bool existing_file(const std::string& path) {
    std::error_code code;
    const auto status = fs::status(lapilli::fs::from_utf8(path), code);
    if (code) {
        if (code == std::errc::no_such_file_or_directory) return false;
        throw CliError(code.message() + ", stat '" + path + "'");
    }
    return fs::is_regular_file(status);
}

/** fs.access(path, X_OK) (Windows: existence). */
bool executable(const std::string& path) {
#ifdef _WIN32
    std::error_code code;
    return fs::exists(lapilli::fs::from_utf8(path), code);
#else
    return ::access(path.c_str(), X_OK) == 0;
#endif
}

void make_executable(const std::string& path) {
    std::error_code code;
    fs::permissions(lapilli::fs::from_utf8(path),
                    fs::perms::owner_all | fs::perms::group_read | fs::perms::group_exec | fs::perms::others_read
                        | fs::perms::others_exec,
                    fs::perm_options::replace, code);
}

/** readFile(path, "utf8"), nullopt for ENOENT. */
std::optional<std::string> read_optional(const std::string& path) {
    const auto result = lapilli::fs::read_file(lapilli::fs::from_utf8(path), std::size_t{1} << 30);
    if (result.status == lapilli::fs::ReadStatus::missing) return std::nullopt;
    if (result.status != lapilli::fs::ReadStatus::ok) {
        std::error_code code;
        if (fs::is_directory(lapilli::fs::from_utf8(path), code)) {
            throw CliError("EISDIR: illegal operation on a directory, read");
        }
        throw CliError("EACCES: permission denied, open '" + path + "'");
    }
    return js::decode_utf8_lossy(result.bytes);
}

std::string json_string(const std::string& value) {
    std::string out = "\"";
    for (const char ch : value) {
        switch (ch) {
        case '"': out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default: out += ch;
        }
    }
    return out + "\"";
}

std::string revisor_command(const PushGuardInstall& options) {
    std::string command;
    if (options.node_path) command = shell_quote(*options.node_path) + " ";
    return command + shell_quote(options.cli_path) + " guard-push --repo " + shell_quote(options.repo_path)
        + " --state " + shell_quote(options.state_path) + " \"$@\"";
}

void write_managed_hook(const std::string& hook_path, const std::optional<std::string>& original_hook_path,
                        const PushGuardInstall& options) {
    const std::string command = revisor_command(options);
    std::vector<std::string> lines;
    if (original_hook_path) {
        lines = {"#!/bin/sh",
                 kManagedHookMarker,
                 "# Revisor original pre-push: " + json_string(*original_hook_path),
                 "input=\"${TMPDIR:-/tmp}/revisor-pre-push-$$\"",
                 "trap 'rm -f \"$input\"' EXIT HUP INT TERM",
                 "cat > \"$input\" || exit 1",
                 shell_quote(*original_hook_path) + " \"$@\" < \"$input\" || exit $?",
                 command + " < \"$input\"",
                 "exit $?",
                 ""};
    } else {
        lines = {"#!/bin/sh", kManagedHookMarker, "# Revisor original pre-push: null", "exec " + command, ""};
    }
    std::string script;
    for (std::size_t index = 0; index < lines.size(); ++index) {
        if (index > 0) script += "\n";
        script += lines[index];
    }
    lapilli::fs::write_file(lapilli::fs::from_utf8(hook_path), script, true);
    make_executable(hook_path);
    if (!existing_file(hook_path)) throw CliError("ENOENT: no such file or directory, access '" + hook_path + "'");
}

std::string non_revisor_hook(const std::string& path) {
    return "A non-Revisor pre-push hook already exists and was not overwritten: " + path;
}

std::vector<fs::directory_entry> directory_entries(const std::string& directory, bool missing_is_empty) {
    std::vector<fs::directory_entry> entries;
    std::error_code code;
    fs::directory_iterator iterator(lapilli::fs::from_utf8(directory), code);
    if (code) {
        if (missing_is_empty && code == std::errc::no_such_file_or_directory) return entries;
        throw CliError(code.message() + ", scandir '" + directory + "'");
    }
    for (const auto& entry : iterator) entries.push_back(entry);
    return entries;
}

bool plain_file(const fs::directory_entry& entry) {
    std::error_code code;
    return entry.is_regular_file(code) && !entry.is_symlink(code);
}

} // namespace

std::string shell_quote(const std::string& value) {
    std::string out = "'";
    for (const char ch : value) {
        if (ch == '\'') out += "'\"'\"'";
        else out += ch;
    }
    return out + "'";
}

bool push_guard_needs_install(const PushGuardInstall& options) {
    const std::string common_directory = resolve(options.repo_path, git(options.repo_path, {"rev-parse", "--git-common-dir"}));
    const std::string hook_path = resolve(common_directory, node_path::join({"revisor-hooks", "pre-push"}));
    const std::optional<std::string> content = read_optional(hook_path);
    if (!content) return true;
    const auto contains = [&](const std::string& text) { return content->find(text) != std::string::npos; };
    return !contains(kManagedHookMarker) || !contains(shell_quote(options.cli_path))
        || !contains(shell_quote(options.state_path)) || !contains(shell_quote(options.repo_path))
        || (options.node_path && !contains(shell_quote(*options.node_path)));
}

std::string install_push_guard(const PushGuardInstall& options) {
    const std::string& repo_path = options.repo_path;
    const std::string configured_path = unconfigured_git(repo_path, {"rev-parse", "--git-path", "hooks/pre-push"});
    const std::string existing_hook_path = resolve(repo_path, configured_path);
    const std::string existing = read_optional(existing_hook_path).value_or("");
    const bool managed_existing = existing.find(kManagedHookMarker) != std::string::npos;
    const std::string common_directory = resolve(repo_path, git(repo_path, {"rev-parse", "--git-common-dir"}));
    const std::string managed_directory = resolve(common_directory, "revisor-hooks");
    const std::string hook_path = resolve(managed_directory, "pre-push");
    {
        std::error_code code;
        fs::create_directories(lapilli::fs::from_utf8(managed_directory), code);
        if (code) throw CliError(code.message() + ", mkdir '" + managed_directory + "'");
    }
    std::optional<std::string> source_directory = node_path::dirname(existing_hook_path);
    if (!existing.empty() && !managed_existing && lower(*source_directory) == lower(managed_directory)) {
        throw CliError(non_revisor_hook(existing_hook_path));
    }
    if (lower(*source_directory) == lower(managed_directory)) {
        std::string global_path;
        try {
            global_path = unconfigured_git(repo_path, {"config", "--global", "--get", "core.hooksPath"});
        } catch (const GitError& error) {
            if (error.exit_code() != 1) throw;
        }
        source_directory = global_path.empty() ? std::nullopt : std::optional<std::string>(resolve(repo_path, global_path));
    }
    if (source_directory && unsafe_original_hook_directory(*source_directory, common_directory)) {
        throw CliError("Refusing temporary or Concordia-injected original hooks directory: " + *source_directory);
    }
    if (!existing.empty() && !managed_existing && !source_directory) {
        throw CliError(non_revisor_hook(existing_hook_path));
    }
    if (source_directory && lower(*source_directory) != lower(managed_directory)) {
        for (const auto& entry : directory_entries(*source_directory, true)) {
            const std::string name = lapilli::fs::to_utf8(entry.path().filename());
            if (!plain_file(entry) || name == "pre-push") continue;
            const std::string original_path = resolve(*source_directory, name);
            if (!executable(original_path)) continue;
            const std::string proxy_path = resolve(managed_directory, name);
            lapilli::fs::write_file(lapilli::fs::from_utf8(proxy_path),
                                    "#!/bin/sh\nif [ -x " + shell_quote(original_path) + " ]; then exec "
                                        + shell_quote(original_path) + " \"$@\"; fi\n",
                                    true);
            make_executable(proxy_path);
        }
    }
    for (const auto& entry : directory_entries(managed_directory, false)) {
        const std::string name = lapilli::fs::to_utf8(entry.path().filename());
        if (!plain_file(entry) || name == "pre-push" || name.find(".bak-") != std::string::npos) continue;
        if (!source_directory || !existing_file(resolve(*source_directory, name))) {
            std::error_code code;
            fs::remove(lapilli::fs::from_utf8(resolve(managed_directory, name)), code);
            if (code) throw CliError(code.message() + ", unlink '" + resolve(managed_directory, name) + "'");
        }
    }
    std::optional<std::string> original_hook;
    if (source_directory && existing_file(resolve(*source_directory, "pre-push"))) {
        original_hook = resolve(*source_directory, "pre-push");
    }
    write_managed_hook(hook_path, original_hook, options);
    git(repo_path, {"config", "--local", "core.hooksPath", managed_directory});
    return hook_path;
}

} // namespace revisor::cli
