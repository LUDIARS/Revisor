// Domain: service-link
#include "wire/basis_source.hpp"

#include "common/js_ops.hpp"
#include "worker/review_basis.hpp"
#include "wire/params.hpp"

#include <stdexcept>
#include <utility>

namespace revisor::wire {

using lapilli::Json;

std::shared_ptr<const BasisSource::Tests> BasisSource::tests(const Json& version) {
    if (tests_ && !version.is_null() && version == read_at_) return tests_;
    auto found = std::make_shared<Tests>();
    for (const Json& repository : sources_.repositories()) {
        found->insert_or_assign(text_of(repository, "repository"), worker::test_definition_version(js::get(&repository, "testCases")));
    }
    // The version was read before the records: a write in between makes the next call read them again.
    read_at_ = version;
    tests_ = std::move(found);
    return tests_;
}

BasisOf BasisSource::in_force() {
    const std::lock_guard lock(mutex_);
    const Json settings = sources_.settings();
    return [tests = tests(sources_.records_version()), review = worker::review_policy_version(settings),
            decision = worker::decision_policy_version(settings)](const std::string& repository) -> Json {
        const auto found = tests->find(repository);
        return {{"reviewPolicyVersion", review},
                {"decisionPolicyVersion", decision},
                {"testDefinitionVersion", found == tests->end() ? Json(nullptr) : Json(found->second)}};
    };
}

StateMark BasisSource::mark() {
    const std::lock_guard lock(mutex_);
    const Json settings = sources_.settings();
    const Json version = sources_.records_version();
    if (version.is_null()) throw std::runtime_error("the state database tells no version of its records");
    const Json* merges = js::get(&settings, "autoMergeEnabled");
    std::string rules = worker::review_policy_version(settings) + " " + worker::decision_policy_version(settings)
        + (js::truthy(merges) ? " merges" : "");
    for (const auto& [repository, tests] : *tests(version)) rules += "\n" + repository + " " + tests;
    return {.records = lapilli::json::stringify(version), .rules = std::move(rules)};
}

} // namespace revisor::wire
