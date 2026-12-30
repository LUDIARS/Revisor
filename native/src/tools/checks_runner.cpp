// Domain: native-parity
#include "tools/checks_runner.hpp"

#include "worker/registered_checks.hpp"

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

const Json& at(const Json& args, std::size_t index) {
    static const Json null_value;
    return index < args.size() ? args[index] : null_value;
}

std::string str(const Json& value) { return value.is_string() ? value.get<std::string>() : ""; }

std::vector<std::string> strings(const Json& value) {
    std::vector<std::string> out;
    if (value.is_array())
        for (const Json& item : value) out.push_back(str(item));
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

worker::CheckOptions options_of(const Json& value, Json& events) {
    worker::CheckOptions options;
    options.worktree_path = str(value.value("worktreePath", Json()));
    options.merge_base = str(value.value("mergeBase", Json()));
    options.anatomia_folder = value.value("anatomiaFolder", Json());
    options.augur_folder = str(value.value("augurFolder", Json()));
    if (value.contains("augurBlockTimeoutMs")) options.augur_block_timeout_ms = value["augurBlockTimeoutMs"].get<long long>();
    options.test_cases = value.value("testCases", Json());
    options.plan = value.value("plan", Json());
    options.target_domains = value.value("targetDomains", Json::array());
    if (value.contains("headSha") && value["headSha"].is_string()) options.head_sha = value["headSha"].get<std::string>();
    if (value.contains("env")) options.env = env_of(value["env"]);
    options.platform = str(value.value("platform", Json()));
    options.wait = [&events](int ms) {
        Json event = Json::object();
        event["wait"] = ms;
        events.push_back(event);
    };
    options.on_check_started = [&events](const Json& started) {
        Json event = Json::object();
        event["started"] = started;
        events.push_back(event);
    };
    options.on_check_result = [&events](const Json& result) {
        Json event = Json::object();
        event["result"] = result;
        events.push_back(event);
    };
    return options;
}

Json call(const std::string& name, const Json& args, Json& events) {
    using namespace worker;
    if (name == "runSecurePlannedTests") return run_secure_planned_tests(options_of(at(args, 0), events));
    if (name == "runCppCheckedTests") return run_cpp_checked_tests(options_of(at(args, 0), events));
    if (name == "runCppCodeChecks") return run_cpp_code_checks(options_of(at(args, 0), events));
    if (name == "runNativeDependencyCheck") return run_native_dependency_check(options_of(at(args, 0), events));
    if (name == "runPlannedTests") return run_planned_tests(options_of(at(args, 0), events));
    if (name == "runRegisteredTests") {
        const Json& raw = at(args, 0);
        const CheckOptions options = options_of(raw, events);
        const EnvList env = options.env ? *options.env : lapilli::process::current_environment();
        const EnvList database = raw.contains("databaseEnv") ? env_of(raw["databaseEnv"]) : test_database_environment(env);
        return run_registered_tests(options, options.test_cases, env, database);
    }
    if (name == "captureFailedTestOutput") {
        const Json& result = at(args, 0);
        return capture_failed_test_output(str(result.value("stdout", Json())), str(result.value("stderr", Json())));
    }
    if (name == "setupTestCases") return setup_test_cases(at(args, 0));
    if (name == "experienceEvidenceFor") {
        const Json& options = at(args, 0);
        return experience_evidence_for(str(options.value("worktreePath", Json())), str(options.value("headSha", Json())),
                                       options.value("runIds", Json::array()));
    }
    if (name == "augurBusPlanner") {
        const auto plan_for = augur_bus_planner(str(at(args, 0)));
        Json out = Json::object();
        for (const std::string& domain : strings(at(args, 1))) out[domain] = plan_for(domain);
        return out;
    }
    if (name == "submoduleRetryDelay") {
        const Json& invocation = at(args, 0);
        const auto delay = submodule_retry_delay(str(invocation.value("command", Json())),
                                                 strings(invocation.value("args", Json::array())), at(args, 1),
                                                 at(args, 2).get<int>(), str(at(args, 3)));
        return delay ? Json(*delay) : Json(nullptr);
    }
    if (name == "testsPassed") return tests_passed(at(args, 0));
    if (name == "parseWrittenLines") return parse_written_lines(str(at(args, 0)));
    if (name == "changedSourcePaths") {
        if (!at(args, 1).is_string()) throw std::runtime_error("base ref required");
        return changed_source_paths(str(at(args, 0)), str(at(args, 1)));
    }
    if (name == "resolveAnatomiaCli") return resolve_anatomia_cli(at(args, 0));
    if (name == "configuredProcess")
        return configured_process(at(args, 0), str(at(args, 1)), env_of(at(args, 2)), str(at(args, 3)));
    if (name == "augurOutcome")
        return augur_outcome(str(at(args, 0)), at(args, 1), at(args, 2).get<double>(), at(args, 3).get<double>());
    if (name == "registeredTestEnvironment") return env_json(registered_test_environment(env_of(at(args, 0))));
    if (name == "withoutDbAccess") return env_json(without_db_access(env_of(at(args, 0))));
    if (name == "withoutDbCredentials") return env_json(without_db_credentials(env_of(at(args, 0))));
    if (name == "testDatabaseEnvironment") return env_json(test_database_environment(env_of(at(args, 0))));
    throw std::runtime_error("unknown call " + name);
}

} // namespace

int run_checks_protocol() {
    std::string line;
    while (std::getline(std::cin, line)) {
        if (line.empty()) continue;
        const Json message = Json::parse(line);
        Json answer = Json::object();
        Json events = Json::array();
        try {
            answer["value"] = call(message.value("call", std::string()), message.value("args", Json::array()), events);
        } catch (const std::exception& error) {
            Json failure = Json::object();
            failure["name"] = "Error";
            failure["message"] = error.what();
            answer["error"] = std::move(failure);
        }
        answer["events"] = std::move(events);
        send(answer);
    }
    return 0;
}

} // namespace revisor::tools
