// Domain: review-plan
#include "worker/plan_advisor.hpp"

#include "common/js_json.hpp"
#include "common/js_ops.hpp"
#include "common/js_string.hpp"
#include "common/js_value.hpp"
#include "common/node_path.hpp"
#include "lapilli/fs.hpp"
#include "logic/review_plan.hpp"
#include "worker/node_tools.hpp"
#include "worker/support.hpp"

#include <filesystem>
#include <iostream>

namespace revisor::worker {

using namespace detail;

namespace {

namespace stdfs = std::filesystem;

/** The items `expression.map(...)` walks, throwing the TypeError JS throws for a non-array. */
std::vector<Json> mapped(const Json* value, const std::string& expression) {
    if (js::nullish(value))
        js::throw_type_error(std::string("Cannot read properties of ") + (value == nullptr ? "undefined" : "null")
                             + " (reading 'map')");
    if (!value->is_array()) js::throw_type_error(expression + ".map is not a function");
    return iterate(value);
}

} // namespace

const Json& plan_advisors() {
    static const Json advisors = Json::array({"none", "augur", "reviewer"});
    return advisors;
}

std::string resolve_augur_cli(const Json* augur_folder) {
    if (!is_string(augur_folder) || js::trim(augur_folder->get<std::string>()).empty())
        plain_error("Augur folder is not configured");
    const std::string folder = node_path::resolve({augur_folder->get<std::string>()});
    const std::string cli_path = node_path::join({folder, "bin", "augur.mjs"});
    std::error_code ignored;
    if (!stdfs::exists(lapilli::fs::from_utf8(cli_path), ignored))
        plain_error("ENOENT: no such file or directory, access '" + cli_path + "'");
    std::cerr << "[plan-advisor] augurFolder resolved to " << lapilli::json::stringify(Json(folder)) << "\n";
    return cli_path;
}

Json advisor_request(const Json* request, const Json* plan, const Json* test_cases) {
    Json out = Json::object();
    out["version"] = 1;
    put(out, "repository", member(request, "repository"));
    Json pull_request = Json::object();
    put(pull_request, "number", member(request, "number"));
    const Json* title = member(request, "title");
    pull_request["title"] = js::nullish(title) ? Json(nullptr) : *title;
    out["pullRequest"] = pull_request;
    put(out, "changeProfile", member(plan, "changeProfile"));
    Json stages = Json::array();
    for (const Json& stage : mapped(member(plan, "stages"), "plan.stages")) {
        Json entry = Json::object();
        put(entry, "id", member(&stage, "id"));
        put(entry, "run", member(&stage, "run"));
        put(entry, "reason", member(&stage, "reason"));
        stages.push_back(entry);
    }
    out["stages"] = stages;
    Json cases = Json::array();
    for (const Json& test_case : mapped(test_cases, "testCases")) {
        Json entry = Json::object();
        put(entry, "name", member(&test_case, "name"));
        const Json* kinds = member(&test_case, "kinds");
        entry["kinds"] = js::is_array(kinds) ? *kinds : Json(nullptr);
        const Json* runtime = member(&test_case, "runtime");
        entry["runtime"] = runtime != nullptr && runtime->is_boolean() && runtime->get<bool>();
        const Json* always = member(&test_case, "always");
        entry["always"] = always != nullptr && always->is_boolean() && always->get<bool>();
        cases.push_back(entry);
    }
    out["testCases"] = cases;
    out["stageIds"] = logic::stage_ids();
    return out;
}

std::vector<std::string> parse_advisor_objects(const Json* text) {
    const std::string source = js::nullish(text) ? "" : js::to_string(text);
    std::vector<std::string> documents;
    int depth = 0;
    std::size_t start = 0;
    bool in_string = false;
    bool escaped = false;
    for (std::size_t index = 0; index < source.size(); ++index) {
        const char character = source[index];
        if (in_string) {
            if (escaped) escaped = false;
            else if (character == '\\') escaped = true;
            else if (character == '"') in_string = false;
            continue;
        }
        if (character == '"') {
            in_string = true;
            continue;
        }
        if (character == '{') {
            if (depth == 0) start = index;
            depth += 1;
            continue;
        }
        if (character == '}' && depth > 0) {
            depth -= 1;
            if (depth == 0) documents.push_back(source.substr(start, index + 1 - start));
        }
    }
    return documents;
}

Json parse_advisor_response(const Json* text) {
    const auto documents = parse_advisor_objects(text);
    for (auto it = documents.rbegin(); it != documents.rend(); ++it) {
        try {
            Json value = js::parse_json(*it);
            if (value.is_object()) return value;
        } catch (const std::exception&) {
            // A balanced but invalid document; an earlier one may still be the answer.
        }
    }
    plain_error("advisor response contained no JSON object");
}

std::string advisor_prompt(const Json& payload) {
    return "You are the control planner for a local pull-request review.\n\n"
           "Decide which review stages and which registered checks this specific change needs.\n\n"
           "Do not run anything. Answer with one JSON object and nothing else.\n\n"
           R"(Schema: {"stages":[{"id":"<stage id>","run":true|false,"reason":"<why, Japanese>"}],"testCases":["<test case name>"]})"
           "\n\nOnly the listed stage ids and test case names are valid.\n\n"
           "leakage_scan, anatomia_domain_review, spec_requirements and reviewer_autofix always run and cannot be turned "
           "off.\n\n"
           "A change with no executable content needs neither anatomia_code_analysis nor security_review.\n\n"
           "A change that touches executable content always keeps its test coverage.\n\n"
           "Change under review:\n"
           + lapilli::json::stringify(payload, 2);
}

ProcessCall default_process_call() {
    return [](const Json& options) {
        ProcessRequest request;
        request.command = str_or_empty(member(&options, "command"));
        for (const Json& arg : iterate(member(&options, "args"))) request.args.push_back(js::to_string(&arg));
        request.cwd = str_or_empty(member(&options, "cwd"));
        request.stdin_data = str_or_empty(member(&options, "stdin"));
        const Json* timeout = member(&options, "timeoutMs");
        if (timeout != nullptr && timeout->is_number())
            request.timeout = std::chrono::milliseconds(timeout->get<long long>());
        return process_result_json(run_process(request));
    };
}

Json advise_plan(const Json& input, const ReviewCall& run_review, const ProcessCall& execute) {
    const Json* advisor_value = member(&input, "advisor");
    const Json advisor = advisor_value == nullptr ? Json("none") : *advisor_value;
    const Json* plan = member(&input, "plan");
    const Json plan_value = plan == nullptr ? Json() : *plan;
    if (js::equals(&advisor, "none") || !contains_value(plan_advisors(), advisor)) return plan_value;
    auto with_error = [&](const std::string& message) {
        Json out = js::spread_copy(plan_value);
        out["advisor"] = advisor;
        out["advisorError"] = message;
        return out;
    };
    const Json* leakage_clear = member(&input, "leakageClear");
    if (js::equals(&advisor, "reviewer") && leakage_clear != nullptr && !js::truthy(leakage_clear))
        return with_error("情報流出候補が残るため、外部モデルの管制プランナーは起動しませんでした");
    const Json payload = advisor_request(member(&input, "request"), plan, member(&input, "testCases"));
    try {
        Json advice;
        if (js::equals(&advisor, "augur")) {
            const std::string cli_path = resolve_augur_cli(member(&input, "augurFolder"));
            Json options = Json::object();
            options["command"] = node_program();
            options["args"] = Json::array({cli_path, "review-plan", "--json"});
            put(options, "cwd", member(&input, "cwd"));
            options["stdin"] = lapilli::json::stringify(payload);
            options["timeoutMs"] = 90'000;
            const Json result = execute(options);
            if (!js::truthy(member(&result, "ok"))) {
                std::string detail = js::trim(js::to_string(member(&result, "stderr")));
                if (detail.empty()) detail = js::trim(js::to_string(member(&result, "stdout")));
                if (detail.empty()) detail = "no output";
                plain_error("Augur review-plan failed: " + detail);
            }
            advice = parse_advisor_response(member(&result, "stdout"));
        } else {
            Json options = Json::object();
            put(options, "reviewer", member(&input, "reviewer"));
            put(options, "cwd", member(&input, "cwd"));
            options["prompt"] = advisor_prompt(payload);
            options["timeoutMs"] = 90'000;
            options["readOnly"] = true;
            const Json result = run_review(options);
            if (!js::truthy(member(&result, "ok"))) plain_error("control planner model did not answer");
            advice = parse_advisor_response(member(&result, "stdout"));
        }
        Json advised = js::spread_copy(advice);
        advised["advisor"] = advisor;
        return logic::apply_advised_plan(plan_value, &advised);
    } catch (const std::exception& error) {
        return with_error(message_of(error));
    }
}

} // namespace revisor::worker
