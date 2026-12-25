// Domain: review-plan
#include "worker/review_steps.hpp"

#include "common/js_ops.hpp"
#include "worker/review_runner_support.hpp"
#include "worker/support.hpp"
#include "worker/test_units.hpp"

#include <cstdint>
#include <iostream>

namespace revisor::worker {

using namespace detail;

void StepReport::send(const char* type, const std::string& name, const Json* result) const {
    if (!report_) return;
    Json record = Json::object();
    for (const char* key : {"localPrId", "jobId", "headSha"}) put(record, key, member(&request_, key));
    record["type"] = type;
    record["step"] = name;
    put(record, "result", result);
    try {
        report_(record);
    } catch (const std::exception& error) {
        std::cerr << "Revisor could not record the '" << name << "' step for " << js::to_string(member(&record, "localPrId")) << ": "
                  << error.what() << "\n";
    }
}

void TestSteps::begin(bool repairs) {
    repairs_ = repairs;
    steps_.begin(step::tests);
}

void TestSteps::unit(const Json& event) {
    const std::string name = std::string(step::tests) + "/" + js::to_string(member(&event, "step"));
    if (js::equals(member(&event, "type"), "begun")) {
        // The setup is one more than the bundles.
        if (known_.contains(name) || known_.size() <= kMaxBundleUnits) steps_.begin(name);
        if (known_.size() <= kMaxBundleUnits) known_.insert(name);
        return;
    }
    const Json result = value_or(member(&event, "result"), Json::object());
    const Json* status = member(&result, "status");
    if (repairs_ && (js::equals(status, "failed") || js::equals(status, "error"))) {
        open_[name] = result;
        return;
    }
    open_.erase(name);
    steps_.end(name, result);
}

void TestSteps::end(const Json& ci) {
    for (const auto& [name, result] : open_) steps_.end(name, result);
    open_.clear();
    steps_.end(step::tests, test_counts(ci));
}

std::size_t size_of(const Json* value) { return js::is_array(value) ? value->size() : 0; }

Json analysis_counts(const Json& analysis) {
    Json out = Json::object();
    const Json* functions = member(member(member(&analysis, "quality"), "complexity"), "functions");
    if (functions != nullptr && functions->is_number()) out["functions"] = static_cast<std::int64_t>(functions->get<double>());
    out["violations"] = size_of(member(member(&analysis, "architecture"), "changedViolations"));
    return out;
}

Json test_counts(const Json& ci) {
    std::size_t passed = 0;
    std::size_t skipped = 0;
    if (ci.is_array()) {
        for (const Json& check : ci) {
            if (js::equals(member(&check, "status"), "passed")) ++passed;
            if (js::equals(member(&check, "status"), "skipped")) ++skipped;
        }
    }
    const std::size_t total = size_of(&ci);
    return {{"total", total}, {"passed", passed}, {"failed", total - passed - skipped}, {"skipped", skipped}};
}

Json leakage_counts(const Json& leakage) { return {{"findings", static_cast<std::int64_t>(findings_of(leakage))}}; }

Json security_outcome(const Json& security) {
    Json out = Json::object();
    if (const Json* total = member(&security, "totalFindings"); total != nullptr && total->is_number()) {
        out["findings"] = static_cast<std::int64_t>(total->get<double>());
    }
    out["status"] = js::to_string(member(&security, "status"));
    return out;
}

} // namespace revisor::worker
