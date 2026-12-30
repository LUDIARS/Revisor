// Domain: review-gate
// The versions of the rules and the tests a review is made under: they change with what decides, and with nothing else.
#include "worker/review_basis.hpp"

#include "lapilli/test/check.hpp"

using namespace revisor;
using lapilli::Json;

namespace {

Json settings() {
    return {{"anatomiaReviewGateEnabled", true}, {"costValidationSkipReview", false}, {"securityFailOnSeverity", "high"},
            {"autoMergeEnabled", false}, {"autoMergeRiskThreshold", 15}, {"autoMergeRequiresRuntimeVerificationClear", true}, {"workerCount", 1}};
}
Json with(const char* name, const Json& value) {
    Json out = settings();
    out[name] = value;
    return out;
}
Json job(const Json& reused) {
    return {{"id", "job-2"}, {"request", {{"headSha", "b"}, {"testCases", Json::array({{{"name", "unit"}, {"command", "ctest"}}})}, {"reusedStages", reused}}}};
}

} // namespace

LAPILLI_TEST("what a review reads makes another version of its policy, and the rest does not") {
    const std::string before = worker::review_policy_version(settings());
    LAPILLI_CHECK_EQ(before.size(), std::size_t{16});
    LAPILLI_CHECK(worker::review_policy_version(with("costValidationSkipReview", true)) != before);
    LAPILLI_CHECK(worker::review_policy_version(with("securityFailOnSeverity", "critical")) != before);
    LAPILLI_CHECK_EQ(worker::review_policy_version(with("workerCount", 8)), before);
    LAPILLI_CHECK_EQ(worker::review_policy_version(with("autoMergeRiskThreshold", 40)), before);
}

LAPILLI_TEST("the threshold of the risk is the policy of the decision, which no other review is needed for") {
    const std::string before = worker::decision_policy_version(settings());
    LAPILLI_CHECK(worker::decision_policy_version(with("autoMergeRiskThreshold", 40)) != before);
    LAPILLI_CHECK_EQ(worker::decision_policy_version(with("autoMergeEnabled", true)), before);
    LAPILLI_CHECK_EQ(worker::decision_policy_version(with("costValidationSkipReview", true)), before);
}

LAPILLI_TEST("the registered tests are the same in any order of their members, and not in another order of the tests") {
    const Json tests = Json::array({{{"name", "a"}, {"command", "x"}}, {{"name", "b"}, {"command", "y"}}});
    const Json turned = Json::array({{{"command", "x"}, {"name", "a"}}, {{"command", "y"}, {"name", "b"}}});
    const Json swapped = Json::array({tests[1], tests[0]});
    const std::string version = worker::test_definition_version(&tests);
    LAPILLI_CHECK_EQ(worker::test_definition_version(&turned), version);
    LAPILLI_CHECK(worker::test_definition_version(&swapped) != version);
    const Json none = Json::array();
    LAPILLI_CHECK_EQ(worker::test_definition_version(nullptr), worker::test_definition_version(&none));
    LAPILLI_CHECK(worker::test_definition_version(nullptr) != version);
}

LAPILLI_TEST("a full review is made under the versions in force") {
    const Json begun = job(Json::array());
    const Json earlier = {{"reviewPolicyVersion", "old"}, {"testDefinitionVersion", "older"}};
    const Json basis = worker::review_basis(settings(), begun, &earlier);
    LAPILLI_CHECK_EQ(basis["attemptId"], Json("job-2"));
    LAPILLI_CHECK_EQ(basis["headSha"], Json("b"));
    LAPILLI_CHECK_EQ(basis["reviewPolicyVersion"], Json(worker::review_policy_version(settings())));
    LAPILLI_CHECK_EQ(basis["testDefinitionVersion"], Json(worker::test_definition_version(&begun["request"]["testCases"])));
}

LAPILLI_TEST("a stage that is taken over keeps the version it was made under, and an unknown one stays unknown") {
    const Json earlier = {{"reviewPolicyVersion", "old"}, {"testDefinitionVersion", "older"}};
    const Json review_only = job(Json::array({"review"}));
    const Json basis = worker::review_basis(settings(), review_only, &earlier);
    LAPILLI_CHECK_EQ(basis["reviewPolicyVersion"], Json("old"));
    LAPILLI_CHECK_EQ(basis["testDefinitionVersion"], Json(worker::test_definition_version(&review_only["request"]["testCases"])));
    const Json both = job(Json::array({"review", "tests"}));
    LAPILLI_CHECK_EQ(worker::review_basis(settings(), both, &earlier)["testDefinitionVersion"], Json("older"));
    LAPILLI_CHECK(worker::review_basis(settings(), both, nullptr)["reviewPolicyVersion"].is_null());
    LAPILLI_CHECK(worker::review_basis(settings(), both, nullptr)["testDefinitionVersion"].is_null());
}
