// Domain: review-plan
#include "worker/test_autofix.hpp"

#include "common/js_ops.hpp"
#include "logic/review_plan.hpp"
#include "worker/registered_tests.hpp"
#include "worker/support.hpp"

namespace revisor::worker {

using namespace detail;

Json verification_test_domains(const Json* current_analysis, const Json* previous_analysis) {
    const Json* source = js::coalesce(current_analysis, previous_analysis);
    const Json* domains = member(member(source, "domain"), "targetDomains");
    if (!js::is_array(domains))
        plain_error("Partial verification requires the previous Anatomia result to select registered tests.");
    return *domains;
}

bool is_test_autofix_enabled(const Json* plan) { return logic::stage_enabled(plan, "reviewer_autofix"); }

std::string build_test_autofix_prompt(const Json* request, const Json* ci, const Json* attempt, const Json* max_attempts) {
    Json failures = Json::array();
    for (const Json& outcome : iterate(ci)) {
        if (!js::equals(member(&outcome, "status"), "failed")) continue;
        Json failure = Json::object();
        put(failure, "name", member(&outcome, "name"));
        put(failure, "exitCode", member(&outcome, "exitCode"));
        const Json* output = member(&outcome, "output");
        failure["output"] = js::nullish(output) ? Json("(no captured output)") : *output;
        failures.push_back(failure);
    }
    return "Fix the failing registered tests for " + js::to_string(member(request, "repository")) + "#"
           + js::to_string(member(request, "number")) + ".\n\nThis is autofix attempt " + js::to_string(attempt) + " of "
           + js::to_string(max_attempts)
           + ".\n\nUse only the failure evidence below. Make the smallest scoped source or test correction that restores "
             "the intended behaviour.\n\nYou may read and edit files only. Do not run repository code, install "
             "dependencies, use network access, commit, push, or perform a general review; Revisor reruns the registered "
             "tests.\n\nDo not change a test merely to hide a real product defect.\n\nFailing tests (redacted and "
             "bounded):\n"
           + lapilli::json::stringify(failures, 2);
}

Json run_test_autofix_loop(const Json& initial_ci, const AutofixRepair& repair, const AutofixTests& run_tests,
                           int max_attempts) {
    Json ci = initial_ci;
    Json outputs = Json::array();
    for (int attempt = 1; !tests_passed(ci) && attempt <= max_attempts; attempt += 1) {
        const Json result = repair(ci, attempt, max_attempts);
        if (!js::truthy(member(&result, "ok"))) {
            Json out = Json::object();
            out["ci"] = ci;
            out["attempts"] = attempt;
            out["status"] = "model_failed";
            out["outputs"] = Json::array();
            return out;
        }
        const Json* stdout_text = member(&result, "stdout");
        outputs.push_back(js::nullish(stdout_text) ? Json("") : *stdout_text);
        if (!js::truthy(member(&result, "changed"))) {
            Json out = Json::object();
            out["ci"] = ci;
            out["attempts"] = attempt;
            out["status"] = "stalled";
            out["outputs"] = outputs;
            return out;
        }
        ci = run_tests();
    }
    Json out = Json::object();
    out["ci"] = ci;
    out["attempts"] = outputs.size();
    out["status"] = tests_passed(ci) ? "passed" : "exhausted";
    out["outputs"] = outputs;
    return out;
}

} // namespace revisor::worker
