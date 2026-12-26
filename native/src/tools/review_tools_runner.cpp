// Domain: native-parity
#include "tools/review_tools_runner.hpp"

#include "tools/review_flow_calls.hpp"
#include "tools/reporter_calls.hpp"
#include "tools/notice_calls.hpp"
#include "cli/context.hpp"

#include "worker/registered_checks.hpp"
#include "worker/review_tools.hpp"

#include "common/js_ops.hpp"
#include "common/js_value.hpp"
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

/** The argument at index, or nullptr (undefined) past the end. */
const Json* arg(const Json& args, std::size_t index) { return index < args.size() ? &args[index] : nullptr; }

const Json* key(const Json* object, const char* name) {
    if (object == nullptr || !object->is_object()) return nullptr;
    auto it = object->find(name);
    return it == object->end() ? nullptr : &*it;
}

std::string str(const Json* value) { return value != nullptr && value->is_string() ? value->get<std::string>() : ""; }

bool flag(const Json* value) { return value != nullptr && value->is_boolean() && value->get<bool>(); }

std::vector<std::string> strings(const Json* value) {
    std::vector<std::string> out;
    if (value != nullptr && value->is_array())
        for (const Json& item : *value) out.push_back(item.is_string() ? item.get<std::string>() : "");
    return out;
}

EnvList env_of(const Json& value) {
    EnvList env;
    if (value.is_object())
        for (const auto& [name, item] : value.items())
            if (item.is_string()) env.emplace_back(name, item.get<std::string>());
    return env;
}

/** An env argument: undefined is this process's environment. */
EnvList env_or_process(const Json* value) {
    return value == nullptr ? lapilli::process::current_environment() : env_of(*value);
}

Json env_json(const EnvList& env) {
    Json out = Json::object();
    for (const auto& [name, value] : env) out[name] = value;
    return out;
}

Json string_array(const std::vector<std::string>& values) {
    Json out = Json::array();
    for (const std::string& value : values) out.push_back(value);
    return out;
}

const Json& or_empty_object(const Json* value) {
    static const Json empty = Json::object();
    return value == nullptr ? empty : *value;
}

worker::ReviewerRun reviewer_run(const Json* options) {
    worker::ReviewerRun run;
    const Json* reviewer = key(options, "reviewer");
    run.reviewer = reviewer == nullptr ? Json(nullptr) : *reviewer;
    run.cwd = str(key(options, "cwd"));
    run.prompt = str(key(options, "prompt"));
    if (const Json* timeout = key(options, "timeoutMs"); timeout != nullptr && timeout->is_number())
        run.timeout_ms = timeout->get<long long>();
    run.read_only = flag(key(options, "readOnly"));
    if (const Json* purpose = key(options, "purpose")) run.purpose = str(purpose);
    if (const Json* effort = key(options, "effort")) run.effort = str(effort);
    if (const Json* forced = key(options, "forcedModel")) run.forced_model = *forced;
    if (const Json* forced_effort = key(options, "forcedEffort")) run.forced_effort = str(forced_effort);
    return run;
}

Json call(const std::string& name, const Json& args) {
    using namespace worker;
    const Json* a0 = arg(args, 0);
    const Json* a1 = arg(args, 1);
    const Json* a2 = arg(args, 2);
    if (std::optional<Json> flow = review_flow_call(name, args)) return *flow;
    if (std::optional<Json> reporter = reporter_call(name, args)) return *reporter;
    if (std::optional<Json> notice = notice_call(name, args)) return *notice;

    // ---- Anatomia ----
    if (name == "ensureInitialAnalysis")
        return ensure_initial_analysis(str(key(a0, "cliPath")), str(key(a0, "repoPath")), str(key(a0, "repository")));
    if (name == "analyzePr") {
        AnalyzePrOptions options;
        options.cli_path = str(key(a0, "cliPath"));
        options.cwd = str(key(a0, "cwd"));
        options.base = str(key(a0, "base"));
        options.enforce_dual_layer_domain_gate = flag(key(a0, "enforceDualLayerDomainGate"));
        const Json* orphans = key(a0, "includeProjectOrphans");
        options.include_project_orphans = js::truthy(orphans);
        return analyze_pr(options);
    }
    if (name == "analyzeProjectOrphans")
        return analyze_project_orphans(str(key(a0, "cliPath")), str(key(a0, "cwd")), env_or_process(key(a0, "env")));
    if (name == "evaluateAnatomiaReviewGate") {
        const Json* cli_path = key(a0, "cliPath");
        return evaluate_anatomia_review_gate(or_empty_object(key(a0, "analysis")), cli_path,
                                             key(a0, "plan"), key(a0, "classification"));
    }
    if (name == "runAnatomiaReviewGate") {
        const AnatomiaResolver resolve = [](const Json& folder) { return resolve_anatomia_cli(folder); };
        const AnatomiaAnalyzer analyze = [](const std::string& cli_path, const std::string& cwd, const std::string& base) {
            AnalyzePrOptions options;
            options.cli_path = cli_path;
            options.cwd = cwd;
            options.base = base;
            return analyze_pr(options);
        };
        const Json* folder = key(a0, "anatomiaFolder");
        return run_anatomia_review_gate(key(a0, "enabled"), resolve, analyze, folder == nullptr ? Json() : *folder,
                                        str(key(a0, "cwd")), str(key(a0, "base")), key(a0, "plan"),
                                        key(a0, "classification"));
    }

    // ---- codex-security ----
    if (name == "skippedSecurityScan") return skipped_security_scan(str(a0));
    if (name == "runSecurityScan") {
        const Json* timeout = key(a0, "timeoutMs");
        return run_security_scan(str(key(a0, "worktreePath")), str(key(a0, "diffBase")), or_empty_object(key(a0, "settings")),
                                 timeout != nullptr && timeout->is_number() ? timeout->get<long long>() : 30LL * 60'000);
    }

    // ---- codex runtime ----
    if (name == "codexRuntimeConfig") return codex_runtime_config(env_or_process(a0));
    if (name == "codexSandboxMode") return codex_sandbox_mode(env_or_process(a0));
    if (name == "codexSandboxArgs") return string_array(codex_sandbox_args(js::truthy(a0), env_or_process(a1), str(a2)));
    if (name == "windowsPathToWslPath") return windows_path_to_wsl_path(str(a0));
    if (name == "quoteWslBinary") return quote_wsl_binary(str(a0));
    if (name == "posixShellQuote") return posix_shell_quote(str(a0));
    if (name == "wslLauncherEnv") return env_json(wsl_launcher_env(env_of(or_empty_object(a0))));
    if (name == "buildWslCodexArgs")
        return string_array(build_wsl_codex_args(strings(key(a0, "args")), str(key(a0, "cwd")),
                                                 or_empty_object(key(a0, "config")), str(key(a0, "sharedCliPath"))));
    if (name == "resolveWslModelArgs") return string_array(resolve_wsl_model_args(strings(a0), env_of(or_empty_object(a1))));
    if (name == "runCodexAwareCli") {
        const Json* env = key(a0, "env");
        const Json* timeout = key(a0, "timeoutMs");
        return run_codex_aware_cli(str(key(a0, "name")), strings(key(a0, "args")), str(key(a0, "cwd")), str(key(a0, "stdin")),
                                   timeout != nullptr && timeout->is_number() ? timeout->get<long long>() : 0,
                                   env == nullptr ? std::nullopt : std::optional<EnvList>(env_of(*env)),
                                   str(key(a1, "platform")));
    }

    // ---- the reviewer ----
    if (name == "modelForPurpose") return model_for_purpose(str(a0), a1 == nullptr ? "review" : str(a1));
    if (name == "reviewerInvocation") {
        InvocationOptions options;
        options.read_only = js::truthy(key(a1, "readOnly"));
        if (const Json* purpose = key(a1, "purpose")) options.purpose = str(purpose);
        if (const Json* effort = key(a1, "effort")) options.effort = str(effort);
        if (const Json* session = key(a1, "sessionId"); js::truthy(session)) options.session_id = str(session);
        if (const Json* forced = key(a1, "forcedModel")) options.forced_model = *forced;
        if (const Json* env = key(a1, "env")) options.env = env_of(*env);
        options.platform = str(key(a1, "platform"));
        return reviewer_invocation(str(a0), options);
    }
    if (name == "reviewerForProvider")
        return reviewer_for_provider(a0, str(a1), js::truthy(key(a2, "oppositeModelReviewEnabled")));
    if (name == "alternateReviewer") return alternate_reviewer(str(a0));
    if (name == "reviewerCapacityUnavailable") return reviewer_capacity_unavailable(a0 == nullptr ? Json() : *a0);
    if (name == "forcedReviewerFor") {
        const auto reviewer = forced_reviewer_for(a0);
        return reviewer ? Json(*reviewer) : Json(nullptr);
    }
    if (name == "configuredForcedReviewModel") return configured_forced_review_model(env_or_process(a0));
    if (name == "claudeSessionLogPath") {
        const Json* home = key(a0, "home");
        return claude_session_log_path(str(key(a0, "cwd")), str(key(a0, "sessionId")),
                                       home == nullptr ? home_directory() : str(home));
    }
    if (name == "claudeSessionCapacityUnavailable") {
        const Json* home = key(a0, "home");
        return claude_session_capacity_unavailable(str(key(a0, "cwd")), str(key(a0, "sessionId")),
                                                   home == nullptr ? home_directory() : str(home));
    }
    if (name == "runReviewer") return run_reviewer(reviewer_run(a0));
    if (name == "reviewerFailureSummary") return reviewer_failure_summary(a0, a1);
    if (name == "reviewerFailureError") return reviewer_failure_error(a0, a1);

    // ---- the prompt and the report ----
    if (name == "domainInstruction") return domain_instruction(or_empty_object(a0));
    if (name == "buildReviewerPrompt") return build_reviewer_prompt(or_empty_object(a0));
    if (name == "antipatternInstruction") return antipattern_instruction(a0);
    if (name == "antipatternFindings") return antipattern_findings(a0, a1);
    if (name == "antipatternReportBlock") return antipattern_report_block(a0, a1);
    if (name == "redactedReviewerOutput") return redacted_reviewer_output(a0);
    if (name == "reviewBlockLines") return review_block_lines(a0);
    if (name == "createReviewReport") return create_review_report(or_empty_object(a0));
    if (name == "updateReviewReport") return update_review_report(a0, a1, a2);
    if (name == "reviewReportEntry") return review_report_entry(a0, a1);
    if (name == "finalReviewReportEntry") return final_review_report_entry(a0, a1);
    throw std::runtime_error("unknown call " + name);
}

} // namespace

int run_review_tools_protocol() {
    std::string line;
    while (std::getline(std::cin, line)) {
        if (line.empty()) continue;
        const Json message = Json::parse(line);
        Json answer = Json::object();
        try {
            Json value = call(message.value("call", std::string()), message.value("args", Json::array()));
            if (!value.is_discarded()) answer["value"] = std::move(value);
        } catch (const js::ThrownError& error) {
            answer["error"] = Json{{"name", error.name()}, {"message", error.what()}};
        } catch (const cli::CliError& error) {
            // CliError is the C++ side of RevisorError (src/errors.mjs).
            answer["error"] = Json{{"name", "RevisorError"}, {"message", error.what()}};
        } catch (const std::exception& error) {
            answer["error"] = Json{{"name", "Error"}, {"message", error.what()}};
        }
        send(answer);
    }
    return 0;
}

} // namespace revisor::tools
