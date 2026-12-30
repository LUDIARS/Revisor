// Domain: review-gate
#include "worker/review_basis.hpp"

#include "common/js_ops.hpp"

#include "lapilli/crypto.hpp"

#include <algorithm>
#include <array>
#include <map>
#include <span>
#include <string_view>

namespace revisor::worker {
namespace {

using lapilli::Json;

/** The settings a review reads while it runs. The folders, the number of workers and the notices do not decide anything. */
constexpr std::array<std::string_view, 17> kReviewSettings = {
    "anatomiaReviewGateEnabled", "anatomiaDualLayerGateMode", "fallbackReviewer", "oppositeModelReviewEnabled",
    "forcedReviewModel", "forcedReviewEffort", "largeReviewLineThreshold", "multiDomainReviewThreshold",
    "costValidationSkipReview", "costValidationSkipGenius", "costValidationSkipAnatomiaDomain", "planAdvisor",
    "securityScanEnabled", "securityFailOnSeverity", "securityScanEffort", "securityScanModel",
    "securityMaxCostUsd",
};
constexpr std::array<std::string_view, 2> kDecisionSettings = {"autoMergeRiskThreshold", "autoMergeRequiresRuntimeVerificationClear"};

/** The same members in another order are the same definition. */
Json sorted(const Json& value) {
    if (value.is_array()) {
        Json out = Json::array();
        for (const Json& item : value) out.push_back(sorted(item));
        return out;
    }
    if (!value.is_object()) return value;
    std::map<std::string, Json> members;
    for (const auto& [key, item] : value.items()) members.emplace(key, sorted(item));
    Json out = Json::object();
    for (auto& [key, item] : members) out[key] = std::move(item);
    return out;
}

std::string version_of(const Json& value) { return lapilli::crypto::sha256_hex(lapilli::json::stringify(sorted(value))).substr(0, 16); }

std::string settings_version(const Json& settings, std::span<const std::string_view> names) {
    Json picked = Json::object();
    picked["rules"] = kReviewRulesRevision;
    for (const std::string_view name : names) {
        const Json* value = js::get(&settings, name);
        picked[std::string(name)] = js::nullish(value) ? Json(nullptr) : *value;
    }
    return version_of(picked);
}

} // namespace

std::string review_policy_version(const Json& settings) { return settings_version(settings, kReviewSettings); }

std::string decision_policy_version(const Json& settings) { return settings_version(settings, kDecisionSettings); }

std::string test_definition_version(const Json* test_cases) { return version_of(js::nullish(test_cases) ? Json::array() : *test_cases); }

Json review_basis(const Json& settings, const Json& job, const Json* previous) {
    const Json* request = js::get(&job, "request");
    const Json* listed = js::get(request, "reusedStages");
    const Json reused = js::is_array(listed) ? *listed : Json::array();
    const auto version = [&](const char* stage, const char* name, const std::string& in_force) -> Json {
        if (std::ranges::find(reused, Json(stage)) == reused.end()) return in_force;
        const Json* earlier = js::get(previous, name);
        return js::is_string(earlier) ? *earlier : Json(nullptr);
    };
    const auto text = [](const Json* value) { return js::is_string(value) ? *value : Json(nullptr); };
    return {{"attemptId", text(js::get(&job, "id"))},
            {"headSha", text(js::get(request, "headSha"))},
            {"reviewPolicyVersion", version("review", "reviewPolicyVersion", review_policy_version(settings))},
            {"testDefinitionVersion", version("tests", "testDefinitionVersion", test_definition_version(js::get(request, "testCases")))},
            {"reusedStages", reused}};
}

} // namespace revisor::worker
