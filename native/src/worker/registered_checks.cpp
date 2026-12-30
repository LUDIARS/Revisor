// Domain: review-gate
#include "worker/registered_checks.hpp"

#include "common/js_ops.hpp"
#include "common/node_path.hpp"
#include "logic/review_plan.hpp"
#include "worker/augur_checks.hpp"
#include "worker/check_options.hpp"
#include "worker/cpp_code_checks.hpp"
#include "worker/db_credentials.hpp"
#include "worker/node_tools.hpp"
#include "worker/process.hpp"
#include "worker/registered_tests.hpp"
#include "worker/support.hpp"
#include "worker/test_units.hpp"

#include <cmath>
#include <string>
#include <vector>

namespace revisor::worker {

using namespace detail;

namespace {

Json report_outcomes(const CheckOptions& options, const Json& outcomes) {
    for (const Json& outcome : outcomes) reported(options, outcome);
    return outcomes;
}

std::string test_name(const Json& test_case) { return js::to_string(member(&test_case, "name")); }

Json run_planned_tests(const CheckOptions& options, TestUnits& units) {
    if (!options.test_cases.is_array() || options.test_cases.empty())
        throw std::runtime_error("リポジトリに登録テストがありません");
    const EnvList raw_env = env_of(options);
    const EnvList database_env = test_database_environment(raw_env);
    const EnvList env = registered_test_environment(raw_env);
    const bool ledger_present = file_exists(node_path::join({options.worktree_path, ".augur", "tests.jsonl"}));
    const Json* plan = options.plan.is_null() ? nullptr : &options.plan;
    const Json* code_domain_required = member(member(plan, "changeProfile"), "codeDomainRequired");
    const bool registered_non_code = code_domain_required != nullptr && code_domain_required->is_boolean() &&
                                     !code_domain_required->get<bool>() && target_domain_names(options.target_domains).empty();
    if (ledger_present && !registered_non_code) {
        Json setup_results = Json::array();
        bool setup_ok = true;
        for (const Json& test_case : setup_test_cases(options.test_cases)) {
            Json results = run_registered_tests(options, Json::array({test_case}), env, database_env);
            Json result = results[0];
            result["setup"] = true;
            units.setup_result(result);
            const bool passed = result["status"] == "passed";
            setup_results.push_back(std::move(result));
            if (!passed) {
                setup_ok = false;
                break;
            }
        }
        if (!setup_ok) return setup_results;
        Json bundles = run_augur_domain_bundles(options, env, database_env, units);
        Json all = report_outcomes(options, bundles);
        for (const Json& result : setup_results) all.push_back(result);
        return all;
    }
    const Json selected = logic::selected_test_cases(plan, options.test_cases);
    std::vector<std::string> names;
    for (const Json& test_case : selected) names.push_back(test_name(test_case));
    units.plan(names);
    Json executed = Json::array();
    for (std::size_t i = 0; i < selected.size(); ++i) {
        units.begin(i);
        executed.push_back(run_registered_tests(options, Json::array({selected[i]}), env, database_env)[0]);
        units.end(i, executed.back());
    }
    Json results = executed;
    for (const Json& skipped : logic::skipped_test_outcomes(plan)) results.push_back(skipped);
    if (ledger_present) {
        for (Json& result : results) {
            result["augurLedgerPresent"] = true;
            result["testSelectionMode"] = "registered-non-code";
        }
    } else if (!results.empty()) {
        results[0]["advisory"] = "Augur 台帳未整備 (全体スイートを実行)";
    }
    for (std::size_t i = executed.size(); i < results.size(); ++i) reported(options, results[i]);
    return results;
}

Json run_cpp_checked_tests(const CheckOptions& options, TestUnits& units) {
    Json results = Json::array();
    const Json code = run_cpp_code_checks(options);
    if (!code.is_null()) {
        reported(options, code);
        units.setup_result(code);
        results.push_back(code);
    }
    const Json dependencies = run_native_dependency_check(options);
    if (!dependencies.is_null()) {
        reported(options, dependencies);
        units.setup_result(dependencies);
        results.push_back(dependencies);
    }
    for (const Json& test : run_planned_tests(options, units)) results.push_back(test);
    return results;
}

Json run_secure_planned_tests(const CheckOptions& options, TestUnits& units) {
    const std::string name = "Praesidium security preflight";
    started(options, name);
    const EnvList env = env_of(options);
    std::vector<std::string> args{node_path::join({node_root(), "src", "praesidium", "cli.mjs"}), "--repo",
                                  options.worktree_path};
    if (!options.merge_base.empty()) {
        args.emplace_back("--base");
        args.push_back(options.merge_base);
    }
    const ProcessResult scan = run(node_program(), args, options.worktree_path, env, 60LL * 60'000);
    std::optional<Json> report = scan.exit_code ? try_parse(scan.stdout_text) : std::nullopt;
    if (!report) {
        Json fallback = Json::object();
        fallback["status"] = "error";
        fallback["reason"] = "security inspection failed";
        report = fallback;
    }
    const Json* reported_status = member(&*report, "status");
    std::string status = "error";
    if (js::is_string(reported_status)) {
        const std::string value = reported_status->get<std::string>();
        if (value == "passed" || value == "failed" || value == "error") status = value;
    }
    Json result = Json::object();
    result["name"] = name;
    result["status"] = status;
    const Json* duration = member(&*report, "durationMs");
    result["durationMs"] = js::nullish(duration) ? Json(0) : *duration;
    result["exitCode"] = status == "passed" ? 0 : status == "failed" ? 1 : 2;
    result["security"] = *report;
    if (status != "passed") result["reason"] = "Praesidium blocked unsafe or unverified code";
    std::vector<std::string> advisories;
    const Json* coverage = member(&*report, "coverage");
    const Json* unanalyzed = member(coverage, "nativeNotAnalyzed");
    if (js::is_array(unanalyzed) && !unanalyzed->empty())
        advisories.push_back("Praesidium: " + std::to_string(unanalyzed->size()) +
                             " ファイルは審査ホストで静的解析できなかったため、字句規則を適用しました");
    const Json* host_reports = member(coverage, "nativeHostReports");
    if (host_reports != nullptr && host_reports->is_number() && std::floor(host_reports->get<double>()) == host_reports->get<double>() &&
        host_reports->get<double>() > 0)
        advisories.push_back("Praesidium: host package ヘッダ内で完結した analyzer report " +
                             js::number_to_string(host_reports->get<double>()) + " 件を記録のみとしました (失敗にはしていません)");
    if (!advisories.empty()) {
        std::string text = advisories[0];
        for (std::size_t i = 1; i < advisories.size(); ++i) text += " / " + advisories[i];
        result["advisory"] = text;
    }
    if (status != "passed") {
        Json summary = Json::object();
        for (const char* key : {"reason", "reasonCode", "findings", "checks"})
            if (const Json* value = member(&*report, key)) summary[key] = *value;
        result["output"] = limited_output(lapilli::json::stringify(summary), 8000);
    }
    reported(options, result);
    units.setup_result(result);
    Json results = Json::array({result});
    if (status != "passed") return results;
    for (const Json& next : run_cpp_checked_tests(options, units)) results.push_back(next);
    return results;
}

using Checks = Json (*)(const CheckOptions& options, TestUnits& units);

Json with_units(const CheckOptions& options, Checks checks) {
    TestUnits units(options);
    Json results = checks(options, units);
    units.stop(); // when the setup sent the review back before any test
    return results;
}

} // namespace

Json run_planned_tests(const CheckOptions& options) { return with_units(options, run_planned_tests); }
Json run_cpp_checked_tests(const CheckOptions& options) { return with_units(options, run_cpp_checked_tests); }
Json run_secure_planned_tests(const CheckOptions& options) { return with_units(options, run_secure_planned_tests); }

} // namespace revisor::worker
