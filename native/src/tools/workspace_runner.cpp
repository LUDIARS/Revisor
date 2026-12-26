// Domain: native-parity
#include "tools/workspace_runner.hpp"

#include "worker/process.hpp"
#include "worker/workspace.hpp"

#include "lapilli/json.hpp"

#include <iostream>
#include <string>

namespace revisor::tools {
namespace {

using lapilli::Json;
using worker::EnvList;

void send(const Json& message) {
    std::cout << lapilli::json::stringify(message) << "\n";
    std::cout.flush();
}

std::string str(const Json& args, std::size_t index) {
    if (index >= args.size() || !args[index].is_string()) return "";
    return args[index].get<std::string>();
}

const Json& at(const Json& args, std::size_t index) {
    static const Json null_value;
    return index < args.size() ? args[index] : null_value;
}

std::vector<std::string> strings(const Json& value) {
    std::vector<std::string> out;
    if (value.is_array())
        for (const Json& item : value) out.push_back(item.is_string() ? item.get<std::string>() : "");
    return out;
}

EnvList env_of(const Json& value) {
    EnvList env;
    if (value.is_object())
        for (const auto& [key, item] : value.items())
            if (item.is_string()) env.emplace_back(key, item.get<std::string>());
    return env;
}

Json env_json(const EnvList& env) {
    Json out = Json::object();
    for (const auto& [key, value] : env) out[key] = value;
    return out;
}

Json process_json(const worker::ProcessResult& result) {
    Json out = Json::object();
    out["ok"] = result.ok;
    out["stdout"] = result.stdout_text;
    out["stderr"] = result.stderr_text;
    out["exitCode"] = result.exit_code ? Json(*result.exit_code) : Json(nullptr);
    if (result.timed_out) out["timedOut"] = true;
    return out;
}

worker::Worktrees worktrees_of(const Json& value) {
    worker::Worktrees worktrees;
    worktrees.root = value.value("root", std::string());
    worktrees.head = value.value("head", std::string());
    worktrees.base = value.value("base", std::string());
    worktrees.merge_base = value.value("mergeBase", std::string());
    return worktrees;
}

Json call(const std::string& name, const Json& args) {
    using namespace worker;
    if (name == "runProcess") {
        const Json& options = at(args, 0);
        ProcessRequest request;
        request.command = options.value("command", std::string());
        request.args = strings(options.value("args", Json::array()));
        request.cwd = options.value("cwd", std::string());
        request.stdin_data = options.value("stdin", std::string());
        if (options.contains("timeoutMs")) request.timeout = std::chrono::milliseconds(options["timeoutMs"].get<long long>());
        if (options.contains("env")) request.env = env_of(options["env"]);
        request.one_shot = options.value("oneShot", false);
        return process_json(run_process(request));
    }
    if (name == "runNamedCli") {
        const Json& options = at(args, 0);
        std::optional<EnvList> env;
        if (options.contains("env")) env = env_of(options["env"]);
        return process_json(run_named_cli(options.value("name", std::string()), strings(options.value("args", Json::array())),
                                          options.value("cwd", std::string()), options.value("stdin", std::string()),
                                          std::chrono::milliseconds(options.value("timeoutMs", 600000LL)), env));
    }
    if (name == "isGitCommand") return is_git_command(str(args, 0));
    if (name == "resolveTrustConfigPath") {
        const auto path = resolve_trust_config_path(env_of(at(args, 0)));
        return path ? Json(*path) : Json(nullptr);
    }
    if (name == "buildTrustConfig") {
        const Json& user = at(args, 0);
        return build_trust_config(user.is_string() ? std::optional<std::string>(user.get<std::string>()) : std::nullopt,
                                  strings(at(args, 1)));
    }
    if (name == "gitTrustEnv") return env_json(git_trust_env(env_of(at(args, 0)), strings(at(args, 1))));
    if (name == "git") return git(str(args, 0), strings(at(args, 1)));
    if (name == "gitWithoutLfs") return git_without_lfs(str(args, 0), strings(at(args, 1)));
    if (name == "assertSafeRef") {
        assert_safe_ref(str(args, 0), str(args, 1));
        return Json(nullptr);
    }
    if (name == "assertSafeSha") {
        assert_safe_sha(at(args, 0), str(args, 1));
        return Json(nullptr);
    }
    if (name == "resolveScratchRoot") return resolve_scratch_root(at(args, 0));
    if (name == "makeScratchDir") return make_scratch_dir(str(args, 0), at(args, 1));
    if (name == "trackedChanges") return tracked_changes(str(args, 0));
    if (name == "branchWorktree") {
        const auto path = branch_worktree(str(args, 0), str(args, 1));
        return path ? Json(*path) : Json(nullptr);
    }
    if (name == "isAncestor") return is_ancestor(str(args, 0), str(args, 1), str(args, 2));
    if (name == "resolveReviewDiffOrigin") {
        const Json& options = at(args, 0);
        return resolve_review_diff_origin(options.value("sourceRepoPath", std::string()), options.value("baseRepoPath", std::string()),
                                          options.value("headRef", std::string()), options.value("baseRef", std::string()));
    }
    if (name == "inspectLocalPullRequest") return inspect_local_pull_request(str(args, 0), str(args, 1), str(args, 2));
    if (name == "prepareLocalWorktrees") {
        const Worktrees worktrees = prepare_local_worktrees(at(args, 0), at(args, 1).is_null() ? Json::object() : at(args, 1));
        Json out = Json::object();
        out["root"] = worktrees.root;
        out["head"] = worktrees.head;
        out["base"] = worktrees.base;
        out["mergeBase"] = worktrees.merge_base;
        if (!worktrees.checkout.empty()) out["checkout"] = worktrees.checkout;
        return out;
    }
    if (name == "cleanupWorktrees") {
        cleanup_worktrees(str(args, 0), worktrees_of(at(args, 1)));
        return Json(nullptr);
    }
    if (name == "diffPatchId") return diff_patch_id(str(args, 0), at(args, 1), at(args, 2));
    if (name == "revisorAutofixOnly") return revisor_autofix_only(str(args, 0), at(args, 1), at(args, 2));
    if (name == "advanceLocalBranch") return advance_local_branch(str(args, 0), str(args, 1), str(args, 2), str(args, 3));
    if (name == "commitAndAdvanceAutofix") return commit_and_advance_autofix(str(args, 0), str(args, 1), at(args, 2));
    if (name == "readChangeProfile") return read_change_profile(str(args, 0), str(args, 1));
    if (name == "parseGitlinkPaths") return parse_gitlink_paths(str(args, 0));
    throw WorkspaceError("unknown call " + name);
}

} // namespace

int run_workspace_protocol() {
    std::string line;
    while (std::getline(std::cin, line)) {
        if (line.empty()) continue;
        const Json message = Json::parse(line);
        Json answer = Json::object();
        try {
            answer["value"] = call(message.value("call", std::string()), message.value("args", Json::array()));
        } catch (const worker::WorkspaceError& error) {
            Json failure = Json::object();
            failure["name"] = error.name();
            failure["message"] = error.what();
            if (error.exit_code()) failure["exitCode"] = *error.exit_code();
            answer["error"] = std::move(failure);
        } catch (const std::invalid_argument& error) {
            Json failure = Json::object();
            failure["name"] = "TypeError";
            failure["message"] = error.what();
            answer["error"] = std::move(failure);
        } catch (const std::exception& error) {
            Json failure = Json::object();
            failure["name"] = "Error";
            failure["message"] = error.what();
            answer["error"] = std::move(failure);
        }
        send(answer);
    }
    return 0;
}

} // namespace revisor::tools
