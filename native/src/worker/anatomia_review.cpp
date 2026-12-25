// Domain: review-plan
#include "worker/anatomia_review.hpp"

#include "common/js_json.hpp"
#include "common/js_ops.hpp"
#include "common/js_string.hpp"
#include "common/node_path.hpp"
#include "lapilli/one_shot.hpp"
#include "logic/review_gate.hpp"
#include "logic/review_plan.hpp"
#include "worker/registered_checks.hpp"
#include "worker/support.hpp"

#include <limits>
#include <stdexcept>

namespace revisor::worker {

using namespace detail;

namespace {

namespace one_shot = lapilli::one_shot;

void env_set(EnvList& env, const std::string& key, const std::string& value) {
    for (auto& [name, item] : env)
        if (name == key) {
            item = value;
            return;
        }
    env.emplace_back(key, value);
}

ProcessResult run(const std::string& command, std::vector<std::string> args, const std::string& cwd,
                  const EnvList& env, long long timeout_ms) {
    ProcessRequest request;
    request.command = command;
    request.args = std::move(args);
    request.cwd = cwd;
    request.env = env;
    request.timeout = std::chrono::milliseconds(timeout_ms);
    return run_process(request);
}

std::string normalize_anatomia_path(const Json* path) {
    if (path == nullptr || !path->is_string()) {
        std::string received;
        if (path == nullptr) received = "undefined";
        else if (path->is_null()) received = "null";
        else if (path->is_boolean()) received = std::string("type boolean (") + (path->get<bool>() ? "true" : "false") + ")";
        else if (path->is_number()) received = "type number (" + js::to_string(path) + ")";
        else if (path->is_array()) received = "an instance of Array";
        else received = "an instance of Object";
        type_error("The \"paths[0]\" argument must be of type string. Received " + received);
    }
    std::string out = node_path::resolve({path->get<std::string>()});
    for (char& c : out)
        if (c == '\\') c = '/';
    while (!out.empty() && out.back() == '/') out.pop_back();
    return js::to_lower_case(out);
}

std::string run_anatomia(const std::string& cli_path, const std::string& cwd, const std::vector<std::string>& args,
                         long long timeout_ms = 10LL * 60'000) {
    std::vector<std::string> argv{cli_path};
    argv.insert(argv.end(), args.begin(), args.end());
    const EnvList env = anatomia_analysis_env();
    const ProcessResult result = run(node_program(), argv, cwd, env, timeout_ms);
    if (!result.ok) {
        std::string label;
        for (std::size_t i = 0; i < args.size() && i < 2; ++i) label += (i ? " " : "") + args[i];
        const std::string detail = js::trim(result.stderr_text);
        throw std::runtime_error("Anatomia " + label + " failed: " + (detail.empty() ? js::trim(result.stdout_text) : detail));
    }
    return result.stdout_text;
}

Json parse_labeled(const std::string& text, const std::string& label) {
    auto parsed = try_parse(text);
    if (!parsed) throw std::runtime_error(label + " returned invalid JSON");
    return *parsed;
}

bool is_blocking_dual_layer(const Json& analysis) {
    const auto blocking = [&](std::string_view section) {
        const Json* value = member(member(member(&analysis, section), "dualLayer"), "blocking");
        return value != nullptr && value->is_boolean() && value->get<bool>();
    };
    return blocking("domain") || blocking("spec");
}

Json unavailable_analysis(const std::string& reason) {
    Json analysis = Json::parse(R"({"availability":{"status":"unavailable","reason":""},
        "domain":{"hasTargetDomain":true,"targetDomains":[],"unassignedAnchors":[]},
        "quality":{"changedFunctions":[],"changedOrphans":[],"complexity":{"score":100,"functions":0}},
        "architecture":{"verify":{"pass":true,"gates":[]},"changedViolations":[]}})");
    analysis["availability"]["reason"] = reason;
    return analysis;
}

} // namespace

EnvList anatomia_analysis_env(const EnvList& extra) {
    EnvList env = process_env();
    auto role = env_value(env, "REVISOR_ANATOMIA_MODEL");
    if (!role || role->empty()) role = "sonnet";
    env_set(env, "ANATOMIA_LLM_MODEL", one_shot::resolve_model(role, one_shot::Provider::claude, env));
    for (const auto& [key, value] : extra) env_set(env, key, value);
    return env;
}

Json ensure_initial_analysis(const std::string& cli_path, const std::string& repo_path, const std::string& repository) {
    const Json listed = parse_labeled(run_anatomia(cli_path, repo_path, {"project", "list", "--json"}), "Anatomia project list");
    const std::string normalized_repo = normalize_anatomia_path(&Json::object().emplace("p", repo_path).first.value());
    Json project;
    bool found = false;
    const Json* projects = read_property(&listed, "projects");
    if (!js::nullish(projects)) {
        if (!projects->is_array()) type_error("listed.projects?.find is not a function");
        for (const Json& candidate : *projects) {
            if (normalize_anatomia_path(read_property(&candidate, "rootPath")) == normalized_repo) {
                project = candidate;
                found = true;
                break;
            }
        }
    }
    if (!found) {
        const std::size_t slash = repository.rfind('/');
        const std::string name = slash == std::string::npos ? repository : repository.substr(slash + 1);
        project = parse_labeled(run_anatomia(cli_path, repo_path, {"project", "add", name, repo_path, "--json"}),
                                "Anatomia project add");
    }
    const std::string id = js::to_string(read_property(&project, "id"));
    const Json analysis =
        parse_labeled(run_anatomia(cli_path, repo_path, {"project", "analyze", id, "--json"}), "Anatomia project analyze");
    Json out = Json::object();
    out["project"] = project;
    out["analysis"] = analysis;
    return out;
}

Json analyze_project_orphans(const std::string& cli_path, const std::string& cwd, const EnvList& env) {
    Json out = Json::object();
    out["status"] = "unavailable";
    const ProcessResult result = run(node_program(), {cli_path, "review", "--repo", cwd, "--json"}, cwd, env, 10LL * 60'000);
    if (!result.ok) {
        out["reason"] = "Project orphan analysis did not complete";
        return out;
    }
    auto report = try_parse(result.stdout_text);
    if (!report) {
        out["reason"] = "Project orphan analysis returned no usable result";
        return out;
    }
    const Json* count = member(member(&*report, "summary"), "orphans");
    if (!is_safe_integer(count) || count->get<double>() < 0) {
        out["reason"] = "Project orphan analysis returned no usable count";
        return out;
    }
    Json measured = Json::object();
    measured["status"] = "measured";
    measured["scope"] = "project";
    measured["count"] = *count;
    return measured;
}

Json analyze_pr(const AnalyzePrOptions& options) {
    const EnvList env = anatomia_analysis_env({{"ANATOMIA_CACHE", "off"}});
    std::vector<std::string> args{options.cli_path, "pr-review", "--repo", options.cwd, "--base", options.base, "--json"};
    if (options.enforce_dual_layer_domain_gate) args.emplace_back("--enforce-dual-layer-domain-gate");
    const ProcessResult result = run(node_program(), args, options.cwd, env, 10LL * 60'000);
    if (!result.ok) {
        if (options.enforce_dual_layer_domain_gate) {
            auto analysis = try_parse(result.stdout_text);
            if (analysis && is_blocking_dual_layer(*analysis)) return *analysis;
        }
        const std::string detail = js::trim(result.stderr_text);
        throw std::runtime_error("Anatomia PR analysis failed: " + (detail.empty() ? js::trim(result.stdout_text) : detail));
    }
    Json analysis = parse_labeled(result.stdout_text, "Anatomia PR analysis");
    if (options.include_project_orphans) {
        if (analysis.is_null()) cannot_read(&analysis, "quality");
        Json orphans = analyze_project_orphans(options.cli_path, options.cwd, env);
        if (analysis.is_object()) {
            Json quality = js::spread_copy(analysis.value("quality", Json()));
            quality["projectOrphans"] = orphans;
            analysis["quality"] = quality;
        }
    }
    return analysis;
}

Json evaluate_anatomia_review_gate(const Json& analysis, const Json* cli_path, const Json* plan, const Json* classification) {
    Json input = Json::object();
    input["finalAnalysis"] = analysis;
    input["complexityScoreDelta"] = nullptr;
    input["threshold"] = std::numeric_limits<double>::infinity();
    input["reviewerOutput"] = "";
    input["leakage"] = Json{{"totalFindings", 0}};
    input["ci"] = Json::array();
    for (const char* key : {"docsOnly", "docsOrConfigOnly", "codeDomainRequired"})
        if (const Json* value = read_property(classification, key)) input[key] = *value;
    input["domainReviewEnabled"] = logic::stage_enabled(plan, "anatomia_domain_review");
    if (plan != nullptr) input["plan"] = *plan;
    input["security"] = nullptr;
    const Json outcome = logic::gate_outcome(input);
    Json reasons = outcome.value("reasons", Json::array());
    const Json* architecture = read_property(&analysis, "architecture");
    const Json* violations = read_property(architecture, "changedViolations");
    std::size_t taken = 0;
    if (!js::nullish(violations)) {
        if (!violations->is_array()) type_error("(analysis.architecture.changedViolations ?? []).map is not a function");
        for (const Json& violation : *violations) {
            const Json* message = read_property(&violation, "message");
            const Json* rule = member(&violation, "rule");
            const std::string text =
                js::truthy(message) ? js::to_string(message) : js::truthy(rule) ? js::to_string(rule) : "unspecified";
            if (taken < 20) reasons.push_back("Anatomia changed violation: " + text);
            ++taken;
        }
    }
    Json out = Json::object();
    out["status"] = reasons.empty() ? "passed" : "blocked";
    out["message"] = reasons.empty() ? std::string("Anatomia review gate passed.")
                                     : "Anatomia review gate found " + std::to_string(reasons.size()) + " blocking reason(s).";
    out["reasons"] = reasons;
    out["advisories"] = outcome.value("advisories", Json::array());
    out["analysis"] = analysis;
    if (cli_path != nullptr) out["cliPath"] = *cli_path;
    return out;
}

Json run_anatomia_review_gate(const Json* enabled, const AnatomiaResolver& resolve_cli, const AnatomiaAnalyzer& analyze,
                              const Json& anatomia_folder, const std::string& cwd, const std::string& base,
                              const Json* plan, const Json* classification) {
    if (!js::truthy(enabled)) {
        Json out = Json::object();
        out["status"] = "disabled";
        out["message"] = "Anatomia review gate is disabled by settings.";
        out["analysis"] = nullptr;
        out["cliPath"] = nullptr;
        return out;
    }
    std::string reason = "Anatomia CLI could not be resolved";
    try {
        const std::string cli_path = resolve_cli(anatomia_folder);
        reason = "Anatomia PR analysis failed";
        const Json analysis = analyze(cli_path, cwd, base);
        const Json cli_json = cli_path;
        return evaluate_anatomia_review_gate(analysis, &cli_json, plan, classification);
    } catch (...) {
        Json out = Json::object();
        out["status"] = "blocked";
        out["unavailable"] = true;
        out["message"] = "Anatomia review gate blocked because analysis was unavailable: " + reason + ".";
        out["reasons"] = Json::array({"Anatomia analysis unavailable: " + reason});
        out["advisories"] = Json::array();
        out["analysis"] = unavailable_analysis(reason);
        out["cliPath"] = nullptr;
        out["reason"] = reason;
        return out;
    }
}

} // namespace revisor::worker
