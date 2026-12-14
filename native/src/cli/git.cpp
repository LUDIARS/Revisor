#include "cli/git.hpp"

#include "common/js_regex.hpp"
#include "common/js_string.hpp"
#include "common/node_path.hpp"
#include "lapilli/fs.hpp"

namespace revisor::cli {
namespace {

std::string subcommand(const Args& args) {
    for (std::size_t i = 0; i < args.size(); ++i) {
        if (args[i] == "-c" || args[i] == "--config-env") {
            ++i;
            continue;
        }
        if (args[i].rfind('-', 0) == 0) continue;
        return args[i];
    }
    return args.empty() ? "" : args[0];
}

std::string replace_backslashes(std::string text) {
    for (char& c : text)
        if (c == '\\') c = '/';
    return text;
}

/** managedGitInvocation's program (without trust config: the CLI passes no source safe.directory). */
std::string git_program(const Env& env) {
#ifdef _WIN32
    std::string root;
    if (auto configured = env.non_empty("REVISOR_GIT_ROOT")) {
        root = *configured;
    } else if (auto local = env.non_empty("LOCALAPPDATA")) {
        root = node_path::join({*local, "LUDIARS", "Revisor", "git"});
    } else {
        throw CliError("Revisor managed Git is not configured: LOCALAPPDATA and REVISOR_GIT_ROOT are both missing.");
    }
    if (js::to_lower_case(replace_backslashes(node_path::normalize(root))).find("/atlassian/sourcetree/") != std::string::npos) {
        throw CliError("Revisor refuses the SourceTree Git runtime: " + root);
    }
    const std::string program = node_path::join({root, "cmd", "git.exe"});
    if (!exists(program)) {
        throw CliError("Revisor managed Git is incomplete at " + root + "; missing: " + program
                       + ". Run npm run install:git -- --source <complete Git for Windows root>.");
    }
    return program;
#else
    return env.non_empty("REVISOR_GIT_BIN").value_or("git");
#endif
}

} // namespace

GitRun run_git(const std::string& cwd, const Args& args, std::chrono::milliseconds timeout,
               const std::optional<std::string>& stdin_data, const lapilli::process::EnvList* extra_env,
               const std::vector<std::string>* env_remove) {
    GitRun run;
    std::string program;
    try {
        program = git_program(Env::current());
    } catch (const CliError& error) {
        run.stderr_text = error.what();
        return run;
    }
    lapilli::process::Spec spec;
    spec.argv.push_back(program);
    if (!cwd.empty()) {
        spec.argv.push_back("-c");
        spec.argv.push_back("safe.directory=" + replace_backslashes(node_path::resolve({cwd})));
    }
    spec.argv.insert(spec.argv.end(), args.begin(), args.end());
    if (!cwd.empty()) spec.cwd = lapilli::fs::from_utf8(cwd);
    spec.timeout = timeout;
    if (stdin_data && !stdin_data->empty()) spec.stdin_data = *stdin_data;
    if (extra_env != nullptr) spec.env = *extra_env;
    if (env_remove != nullptr) spec.env_remove = *env_remove;
    const lapilli::process::Result result = lapilli::process::run(spec);
    if (result.spawn_error) {
        run.stderr_text = "spawn " + program + " " + result.spawn_error->errno_name;
        return run;
    }
    run.stdout_text = js::decode_utf8_lossy(result.out);
    run.stderr_text = js::decode_utf8_lossy(result.err);
    if (result.timed_out) {
        run.stderr_text += "\nprocess timed out";
        return run;
    }
    if (result.exit_code >= 0) run.exit_code = result.exit_code;
    run.ok = result.exit_code == 0 && !result.cancelled && !result.output_overflow;
    return run;
}

std::string git(const std::string& cwd, const Args& args, std::chrono::milliseconds timeout) {
    const GitRun run = run_git(cwd, args, timeout);
    if (!run.ok) {
        const std::string err = js::trim(run.stderr_text);
        throw GitError("git " + subcommand(args) + " failed: " + (err.empty() ? js::trim(run.stdout_text) : err), run.exit_code);
    }
    return js::trim(run.stdout_text);
}

void assert_safe_ref(const std::string& value, const std::string& label) {
    static const js::JsRegex pattern("^(?![-/])(?!.*(?:\\.\\.|@\\{|\\/\\/))[A-Za-z0-9._/-]+(?<!\\/)$");
    if (!pattern.test(value)) throw CliError(label + " is not a safe Git ref");
}

void assert_safe_sha(const Json* value, const std::string& label) {
    static const js::JsRegex pattern("^[0-9a-fA-F]{7,64}$");
    if (value == nullptr || !value->is_string() || !pattern.test(value->get<std::string>())) {
        throw CliError(label + " is not a Git object name");
    }
}

} // namespace revisor::cli
