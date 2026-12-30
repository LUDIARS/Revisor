// Domain: review-gate
#include "worker/registered_tests.hpp"

#include "common/js_date.hpp"
#include "common/js_ops.hpp"
#include "common/js_string.hpp"
#include "common/node_path.hpp"
#include "logic/leakage.hpp"
#include "worker/check_options.hpp"
#include "worker/db_credentials.hpp"
#include "worker/process.hpp"
#include "worker/support.hpp"

#include <algorithm>
#include <cmath>
#include <thread>

namespace revisor::worker {

using namespace detail;

namespace {

std::string test_cwd(const std::string& worktree_path, const std::string& configured_cwd) {
    const std::string path = node_path::resolve({worktree_path, configured_cwd});
    // path.relative(resolve(worktreePath), path), enough to see whether it starts with "..".
    const std::string root = node_path::resolve({worktree_path});
    std::string from_root;
    if (path == root) from_root = "";
    else if (path.size() > root.size() && path.compare(0, root.size(), root) == 0 &&
             (path[root.size()] == node_path::separator() || root.back() == node_path::separator()))
        from_root = path.substr(root.size() + (root.back() == node_path::separator() ? 0 : 1));
    else from_root = "..";
    if (from_root.rfind("..", 0) == 0) throw std::runtime_error("Test cwd escapes the review worktree: " + configured_cwd);
    return path;
}

} // namespace

Json capture_failed_test_output(const std::string& stdout_text, const std::string& stderr_text) {
    const auto trim_end = [](const std::string& text) {
        const auto cps = js::code_points(text);
        std::size_t keep = cps.size();
        while (keep > 0 && js::is_js_space(cps[keep - 1])) --keep;
        // Rebuild the byte prefix of the first `keep` code points.
        std::size_t bytes = 0;
        for (std::size_t i = 0; i < keep; ++i) {
            const char32_t cp = cps[i];
            bytes += cp < 0x80 ? 1 : cp < 0x800 ? 2 : cp < 0x10000 ? 3 : 4;
        }
        return text.substr(0, bytes);
    };
    std::vector<std::string> sections;
    if (!js::trim(stdout_text).empty()) sections.push_back("--- stdout ---\n" + trim_end(stdout_text));
    if (!js::trim(stderr_text).empty()) sections.push_back("--- stderr ---\n" + trim_end(stderr_text));
    if (sections.empty()) return nullptr;
    std::string joined = sections[0];
    for (std::size_t i = 1; i < sections.size(); ++i) joined += "\n\n" + sections[i];
    const std::string text = logic::redact_secret_lines(joined);
    constexpr std::size_t kMax = 12 * 1024;
    Json output = Json::object();
    if (text.size() <= kMax) {
        output["text"] = text;
        output["truncated"] = false;
        return output;
    }
    std::string tail = js::decode_utf8_lossy(std::string_view(text).substr(text.size() - kMax));
    const std::size_t first_break = tail.find('\n');
    std::string from_line_start = first_break == std::string::npos ? tail : tail.substr(first_break + 1);
    static const std::string replacement = "\xEF\xBF\xBD";
    std::size_t skip = 0;
    while (from_line_start.compare(skip, replacement.size(), replacement) == 0) skip += replacement.size();
    from_line_start.erase(0, skip);
    output["text"] = "[truncated: kept the last " + std::to_string(kMax) + " of " + std::to_string(text.size()) + " bytes]\n" +
                     from_line_start;
    output["truncated"] = true;
    return output;
}

Json setup_test_cases(const Json& test_cases) {
    Json out = Json::array();
    if (!test_cases.is_array()) return out;
    for (const Json& test_case : test_cases) {
        const Json* name = member(&test_case, "name");
        if (!js::is_string(name)) continue;
        const std::string trimmed = lower_ascii(js::trim(name->get<std::string>()));
        // /^(?:bootstrap|restore|configure|submodules|setup(?:-.+)?|install(?:-.+)?|.+-install)$/i
        // `.` excludes line terminators; trimmed names hold no leading/trailing ones.
        const auto no_terminator = [](std::string_view text) {
            return text.find('\n') == std::string_view::npos && text.find('\r') == std::string_view::npos &&
                   text.find("\xE2\x80\xA8") == std::string_view::npos && text.find("\xE2\x80\xA9") == std::string_view::npos;
        };
        bool match = trimmed == "bootstrap" || trimmed == "restore" || trimmed == "configure" || trimmed == "submodules" ||
                     trimmed == "setup" || trimmed == "install";
        for (const std::string_view prefix : {std::string_view("setup-"), std::string_view("install-")})
            if (!match && trimmed.size() > prefix.size() && trimmed.compare(0, prefix.size(), prefix) == 0 &&
                no_terminator(std::string_view(trimmed).substr(prefix.size())))
                match = true;
        if (!match && trimmed.size() > 8 && trimmed.ends_with("-install") &&
            no_terminator(std::string_view(trimmed).substr(0, trimmed.size() - 8)))
            match = true;
        if (match) out.push_back(test_case);
    }
    return out;
}

std::vector<std::string> target_domain_names(const Json& target_domains) {
    std::vector<std::string> out;
    if (!target_domains.is_array()) return out;
    for (const Json& domain : target_domains) {
        const Json* name = domain.is_string() ? &domain : member(&domain, "name");
        if (!js::is_string(name)) continue;
        const std::string trimmed = js::trim(name->get<std::string>());
        if (trimmed.empty()) continue;
        if (std::find(out.begin(), out.end(), trimmed) == out.end()) out.push_back(trimmed);
    }
    return out;
}

std::optional<int> submodule_retry_delay(const std::string& command, const std::vector<std::string>& args,
                                         const Json& result, int attempt, const std::string& platform) {
    if (platform != "win32") return std::nullopt;
    const std::string portable = [&] {
        std::string text = command;
        std::replace(text.begin(), text.end(), '\\', '/');
        return text;
    }();
    const std::string name = js::to_lower_case(portable.substr(portable.rfind('/') == std::string::npos ? 0 : portable.rfind('/') + 1));
    if (name != "git" && name != "git.exe") return std::nullopt;
    if (args.size() < 2 || args[0] != "submodule" || args[1] != "update") return std::nullopt;
    const Json* exit_code = member(&result, "exitCode");
    if (exit_code == nullptr || !exit_code->is_number()) return std::nullopt;
    const double code = exit_code->get<double>();
    if (std::floor(code) != code || code <= 0 || js::truthy(member(&result, "ok"))) return std::nullopt;
    const Json* stderr_text = member(&result, "stderr");
    if (!js::is_string(stderr_text) || stderr_text->get<std::string>().find("getaddrinfo() thread failed to start") == std::string::npos)
        return std::nullopt;
    if (attempt == 1) return 2000;
    if (attempt == 2) return 8000;
    return std::nullopt;
}

bool tests_passed(const Json& results) {
    if (!results.is_array() || results.empty()) return false;
    for (const Json& result : results) {
        const Json* status = member(&result, "status");
        if (!js::is_string(status)) return false;
        const std::string value = status->get<std::string>();
        if (value != "passed" && value != "skipped") return false;
    }
    return true;
}

Json configured_process(const Json& test, const std::string& cwd, const EnvList& env, const std::string& platform) {
    Json out = Json::object();
    const std::string command = test.value("command", std::string());
    Json args = test.contains("args") ? test["args"] : Json::array();
    if (platform != "win32" || is_git_command(command)) {
        out["command"] = command;
        out["args"] = args;
    } else {
        std::optional<std::string> comspec;
        for (const auto& [key, value] : env)
            if (key == "ComSpec") comspec = value;
        if (!comspec) comspec = lapilli::process::env_get(lapilli::process::current_environment(), "ComSpec");
        out["command"] = comspec.value_or("cmd.exe");
        Json wrapped = Json::array({"/d", "/s", "/c", command});
        for (const Json& arg : args) wrapped.push_back(arg);
        out["args"] = wrapped;
    }
    out["cwd"] = cwd;
    out["timeoutMs"] = test.contains("timeoutMs") ? test["timeoutMs"] : Json(nullptr);
    return out;
}

Json run_registered_tests(const CheckOptions& options, const Json& test_cases, const EnvList& env,
                          const EnvList& database_env) {
    if (!test_cases.is_array() || test_cases.empty()) throw std::runtime_error("リポジトリに登録テストがありません");
    const EnvList test_env = registered_test_environment(env);
    const EnvList database_test_env = spread_env(test_env, database_env);
    const std::string platform = platform_of(options);
    Json results = Json::array();
    for (const Json& test : test_cases) {
        const std::string name = js::to_string(member(&test, "name"));
        if (options.on_check_started) {
            Json event = Json::object();
            event["name"] = test.contains("name") ? test["name"] : Json(nullptr);
            options.on_check_started(event);
        }
        const double started_at = static_cast<double>(js::now_millis());
        const bool database = member(&test, "database") != nullptr && test["database"] == true;
        const EnvList& child_env = database ? database_test_env : test_env;
        const Json invocation =
            configured_process(test, test_cwd(options.worktree_path, test.value("cwd", std::string(""))), child_env, platform);
        std::vector<std::string> args;
        for (const Json& arg : invocation["args"]) args.push_back(arg.is_string() ? arg.get<std::string>() : js::to_string(&arg));
        const long long timeout_ms =
            invocation["timeoutMs"].is_number() ? invocation["timeoutMs"].get<long long>() : 10LL * 60'000;
        ProcessResult result;
        for (int attempt = 1;; ++attempt) {
            result = run(invocation["command"].get<std::string>(), args, invocation["cwd"].get<std::string>(), child_env,
                         timeout_ms);
            const auto delay =
                submodule_retry_delay(invocation["command"].get<std::string>(), args, process_result_json(result), attempt, platform);
            if (!delay) break;
            if (options.wait) options.wait(*delay);
            else std::this_thread::sleep_for(std::chrono::milliseconds(*delay));
        }
        Json outcome = Json::object();
        outcome["name"] = test.contains("name") ? test["name"] : Json(nullptr);
        outcome["status"] = result.ok ? "passed" : "failed";
        outcome["exitCode"] = result.exit_code ? Json(*result.exit_code) : Json(nullptr);
        outcome["durationMs"] = elapsed_since(started_at);
        if (!result.ok) {
            Json output = capture_failed_test_output(result.stdout_text, result.stderr_text);
            if (!output.is_null()) outcome["output"] = output;
        }
        (void)name;
        results.push_back(outcome);
        reported(options, outcome);
    }
    return results;
}

} // namespace revisor::worker
