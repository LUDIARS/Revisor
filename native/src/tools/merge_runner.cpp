#include "tools/merge_runner.hpp"

#include "common/js_value.hpp"
#include "common/node_path.hpp"
#include "worker/merge_repository.hpp"
#include "worker/workspace.hpp"

#include "lapilli/fs.hpp"
#include "lapilli/json.hpp"

#include <filesystem>
#include <iostream>
#include <string>

namespace revisor::tools {
namespace {

using lapilli::Json;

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

std::string field(const Json& object, const char* key) {
    return object.is_object() && object.contains(key) && object[key].is_string() ? object[key].get<std::string>() : "";
}

std::vector<std::string> strings(const Json& value) {
    std::vector<std::string> out;
    if (value.is_array())
        for (const Json& item : value) out.push_back(item.is_string() ? item.get<std::string>() : "");
    return out;
}

/** recoverMergeIndexLock with a canned Structor: { platform, env, response, removeLock }. */
Json recover_index_lock(const Json& repository, const Json& options) {
    worker::IndexLockRecovery recovery;
    recovery.windows = field(options, "platform") == "win32";
    if (options.contains("env") && options["env"].is_object())
        for (const auto& [key, value] : options["env"].items())
            if (value.is_string()) recovery.env.emplace_back(key, value.get<std::string>());
    Json calls = Json::array();
    const Json response = options.value("response", Json::object());
    const bool remove_lock = options.value("removeLock", false);
    recovery.execute = [&](const std::string& command, const std::vector<std::string>& args, const std::string& cwd,
                           const std::vector<std::pair<std::string, std::string>>& env) {
        Json call = Json::object();
        call["command"] = command;
        call["args"] = Json::array();
        for (const auto& arg : args) call["args"].push_back(arg);
        call["cwd"] = cwd;
        Json names = Json::array();
        for (const auto& entry : env) names.push_back(entry.first);
        call["env"] = names;
        calls.push_back(call);
        if (remove_lock) {
            std::error_code error;
            std::filesystem::remove(lapilli::fs::from_utf8(node_path::join({cwd, ".git", "index.lock"})), error);
        }
        return response;
    };
    Json out = Json::object();
    out["recovered"] = worker::recover_merge_index_lock(repository, recovery);
    out["calls"] = calls;
    return out;
}

Json call(const std::string& name, const Json& args) {
    using namespace worker;
    const MergeGit run_git = default_merge_git();
    if (name == "resolveMergeRepositoryPath") {
        const Json& options = at(args, 0);
        const Json* state_path = options.is_object() && options.contains("statePath") ? &options["statePath"] : nullptr;
        return resolve_merge_repository_path(options.value("repository", Json::object()), state_path);
    }
    if (name == "catchUpMergeBaseFromSource") {
        const Json& options = at(args, 0);
        return catch_up_merge_base_from_source(field(options, "mergeRoot"), field(options, "sourceRoot"),
                                               field(options, "baseRef"), strings(options.value("sourceDirectories", Json::array())),
                                               run_git);
    }
    if (name == "prepareMergeRepository") {
        const Json& options = at(args, 0);
        return prepare_merge_repository(options.value("repository", Json(nullptr)),
                                        options.value("pullRequest", Json(nullptr)), field(options, "statePath"), run_git);
    }
    if (name == "readBaseDivergence") {
        const Json& options = at(args, 0);
        return read_base_divergence(options.value("repository", Json(nullptr)), field(options, "baseRef"), run_git);
    }
    if (name == "advanceMergeBaseAfterBootstrap") {
        const Json& options = at(args, 0);
        return advance_merge_base_after_bootstrap(options.value("repository", Json(nullptr)), field(options, "statePath"),
                                                  field(options, "baseRef"), field(options, "parentSha"),
                                                  field(options, "bootstrapSha"), run_git);
    }
    if (name == "recoverMergeIndexLock") return recover_index_lock(at(args, 0), at(args, 1));
    throw std::runtime_error("unknown call " + name);
}

} // namespace

int run_merge_protocol() {
    std::string line;
    while (std::getline(std::cin, line)) {
        if (line.empty()) continue;
        const Json message = Json::parse(line);
        Json answer = Json::object();
        Json failure = Json::object();
        try {
            answer["value"] = call(message.value("call", std::string()), message.value("args", Json::array()));
        } catch (const worker::WorkspaceError& error) {
            failure["name"] = error.name();
            failure["message"] = error.what();
            if (error.exit_code()) failure["exitCode"] = *error.exit_code();
        } catch (const js::ThrownError& error) {
            failure["name"] = error.name();
            failure["message"] = error.what();
        } catch (const std::exception& error) {
            failure["name"] = "Error";
            failure["message"] = error.what();
        }
        if (!failure.empty()) answer["error"] = std::move(failure);
        send(answer);
    }
    return 0;
}

} // namespace revisor::tools
