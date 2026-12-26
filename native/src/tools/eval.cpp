// Domain: native-parity
#include "tools/eval.hpp"

#include "common/js_value.hpp"
#include "common/js_ops.hpp"
#include "logic/change_classification.hpp"
#include "logic/complexity_comparison.hpp"
#include "logic/external_verification.hpp"
#include "logic/human_decision.hpp"
#include "logic/merge_risk.hpp"
#include "logic/pr_disposition.hpp"
#include "logic/review_gate.hpp"
#include "logic/review_plan.hpp"
#include "logic/risk_reassessment.hpp"
#include "logic/confidential_terms.hpp"
#include "logic/host_identifiers.hpp"
#include "logic/host_policy.hpp"
#include "logic/leak_exclusions.hpp"
#include "logic/leakage.hpp"
#include "logic/local_contracts.hpp"
#include "logic/native_languages.hpp"

#include <functional>
#include <map>

namespace revisor::tools {
namespace {

using lapilli::Json;
using Handler = std::function<Json(const Json&)>;

const Json& arg(const Json& args, std::size_t index) {
    static const Json undefined;  // null stands for undefined
    return index < args.size() ? args[index] : undefined;
}

bool given(const Json& args, std::size_t index) { return index < args.size(); }

bool present(const Json& args, std::size_t index) { return index < args.size() && !args[index].is_null(); }

std::string string_arg(const Json& value, const char* what) {
    if (!value.is_string()) js::throw_type_error(std::string(what) + " must be a string in revisor-native eval.");
    return value.get<std::string>();
}

std::vector<std::string> string_list(const Json& value, const char* what) {
    if (!value.is_array()) js::throw_type_error(std::string(what) + " must be an array of strings in revisor-native eval.");
    std::vector<std::string> list;
    for (const Json& item : value) list.push_back(string_arg(item, what));
    return list;
}

Json language_row(const std::optional<logic::NativeLanguage>& row) {
    if (!row) return nullptr;
    // The Node row object without its pattern, keys in the order the table writes them.
    Json out = Json::object();
    out["language"] = row->language;
    if (!row->either.empty()) out["either"] = row->either;
    out["unit"] = row->unit;
    if (row->module) out["module"] = true;
    if (row->platform) out["platform"] = true;
    if (row->fragment) out["fragment"] = true;
    return out;
}

Json strings(const std::vector<std::string>& list) {
    Json out = Json::array();
    for (const auto& s : list) out.push_back(s);
    return out;
}

std::vector<logic::ConfidentialTerm> terms_arg(const Json& value) {
    std::vector<logic::ConfidentialTerm> terms;
    if (!value.is_array()) return terms;
    for (const Json& item : value) terms.push_back(logic::confidential_term_from_json(item));
    return terms;
}

std::vector<logic::HostDetector> detectors_arg(const Json& value) {
    std::vector<logic::HostDetector> detectors;
    if (!value.is_array()) return detectors;
    for (const Json& item : value) {
        if (!item.is_object() || !item.contains("kind") || !item["kind"].is_string())
            js::throw_type_error("A detector needs a kind in revisor-native eval.");
        const std::string kind = item["kind"].get<std::string>();
        detectors.push_back({item.contains("id") && item["id"].is_string() ? item["id"].get<std::string>() : kind, kind});
    }
    return detectors;
}

std::optional<std::vector<std::string>> exclusions_arg(const Json& value) {
    if (!value.is_object()) return std::nullopt;  // null / undefined: no exclusions
    if (!value.contains("workspaceRoots")) return std::vector<std::string>{};
    return string_list(value["workspaceRoots"], "workspaceRoots");
}

std::optional<logic::ConfidentialPolicy> policy_arg(const Json& value) {
    if (!value.is_object()) return std::nullopt;
    logic::ConfidentialPolicy policy;
    if (value.contains("terms")) policy.terms = terms_arg(value["terms"]);
    if (value.contains("enforcement") && value["enforcement"].is_object()) {
        const Json& enforcement = value["enforcement"];
        if (enforcement.contains("mode") && enforcement["mode"].is_string()) policy.enforcement_mode = enforcement["mode"].get<std::string>();
        if (enforcement.contains("exceptRepositories"))
            policy.except_repositories = string_list(enforcement["exceptRepositories"], "exceptRepositories");
    }
    if (value.contains("categories")) policy.categories = value["categories"];
    if (value.contains("workspaceRoots")) policy.workspace_roots = string_list(value["workspaceRoots"], "workspaceRoots");
    return policy;
}

Json member(const Json& object, const char* key) {
    return object.is_object() && object.contains(key) ? object[key] : Json();
}

// An argument as a JS value: nullptr when it was not given (undefined).
const Json* value_arg(const Json& args, std::size_t index) { return index < args.size() ? &args[index] : nullptr; }

const Json& object_arg(const Json& args, std::size_t index, const char* what) {
    const Json* value = value_arg(args, index);
    if (js::nullish(value))
        js::throw_type_error(std::string("Cannot destructure '") + what + "' as it is " + (value ? "null" : "undefined") + ".");
    return *value;
}

Json optional_string(const std::optional<std::string>& value) { return value ? Json(*value) : Json(); }

const std::map<std::string, Handler>& handlers() {
    static const std::map<std::string, Handler> table = {
        // ---- leakage.mjs
        {"leakage.redactSecretLines",
         [](const Json& a) -> Json {
             const Json& text = arg(a, 0);
             return text.is_string() ? Json(logic::redact_secret_lines(text.get<std::string>())) : Json("");
         }},
        {"leakage.scanTextForLeaks",
         [](const Json& a) -> Json {
             if (!arg(a, 0).is_string()) js::throw_type_error("Leakage scan requires text.");
             const std::string path = present(a, 1) ? string_arg(arg(a, 1), "path") : std::string("metadata");
             return logic::scan_text_for_leaks(arg(a, 0).get<std::string>(), path);
         }},
        {"leakage.scanAddedDiffForLeaks",
         [](const Json& a) -> Json {
             if (!arg(a, 0).is_string()) js::throw_type_error("Leakage scan requires a unified diff string.");
             return logic::scan_added_diff_for_leaks(arg(a, 0).get<std::string>());
         }},
        // ---- host-identifiers.mjs
        {"host-identifiers.containsPrivateIp",
         [](const Json& a) -> Json { return arg(a, 0).is_string() && logic::contains_private_ip(arg(a, 0).get<std::string>()); }},
        {"host-identifiers.containsLocalPath",
         [](const Json& a) -> Json { return arg(a, 0).is_string() && logic::contains_local_path(arg(a, 0).get<std::string>()); }},
        {"host-identifiers.normalizeCategoryModes",
         [](const Json& a) -> Json { return logic::normalize_category_modes(arg(a, 0), !given(a, 0)); }},
        {"host-identifiers.normalizeWorkspaceRoots",
         [](const Json& a) -> Json { return strings(logic::normalize_workspace_roots(arg(a, 0), !given(a, 0))); }},
        {"host-identifiers.localPathsAllUnderRoots",
         [](const Json& a) -> Json {
             if (!arg(a, 0).is_string() || !arg(a, 1).is_array()) return false;
             return logic::local_paths_all_under_roots(arg(a, 0).get<std::string>(), string_list(arg(a, 1), "roots"));
         }},
        {"host-identifiers.enabledBuiltinDetectors",
         [](const Json& a) -> Json {
             Json out = Json::array();
             for (const auto& kind : logic::enabled_builtin_detector_kinds(given(a, 0) ? arg(a, 0) : Json::object()))
                 out.push_back(Json{{"id", kind}, {"kind", kind}});
             return out;
         }},
        // ---- confidential-terms.mjs
        {"confidential-terms.confidentialTermMatches",
         [](const Json& a) -> Json {
             return logic::confidential_term_matches(string_arg(arg(a, 0), "text"), logic::confidential_term_from_json(arg(a, 1)));
         }},
        {"confidential-terms.loadConfidentialPolicy",
         [](const Json& a) -> Json {
             const auto policy = logic::load_confidential_policy(arg(a, 0).is_string() ? std::optional<std::string>(arg(a, 0).get<std::string>()) : std::nullopt);
             return policy ? logic::confidential_policy_to_json(*policy) : Json();
         }},
        {"confidential-terms.loadConfidentialTerms",
         [](const Json& a) -> Json {
             const auto policy = logic::load_confidential_policy(arg(a, 0).is_string() ? std::optional<std::string>(arg(a, 0).get<std::string>()) : std::nullopt);
             return policy ? logic::confidential_policy_to_json(*policy)["terms"] : Json();
         }},
        {"confidential-terms.isConfidentialTermsEnforced",
         [](const Json& a) -> Json {
             const auto policy = policy_arg(arg(a, 0));
             return logic::is_confidential_terms_enforced(policy ? &*policy : nullptr, arg(a, 1));
         }},
        {"confidential-terms.isConfidentialKindEnforced",
         [](const Json& a) -> Json {
             const auto policy = policy_arg(arg(a, 0));
             const Json& kind = arg(a, 2);
             return logic::is_confidential_kind_enforced(policy ? &*policy : nullptr, arg(a, 1),
                                                         kind.is_string() ? std::optional<std::string>(kind.get<std::string>()) : std::nullopt);
         }},
        {"confidential-terms.confidentialTermsPath",
         [](const Json& a) -> Json { return optional_string(logic::confidential_terms_path(arg(a, 0))); }},
        {"confidential-terms.scanAddedDiffForConfidentialTerms",
         [](const Json& a) -> Json {
             const Json& options = arg(a, 2);
             logic::ScanOptions scan;
             if (options.is_object() && options.contains("changedPaths")) scan.changed_paths = options["changedPaths"];
             scan.detectors = detectors_arg(member(options, "detectors"));
             scan.exclusions = exclusions_arg(member(options, "exclusions"));
             return logic::scan_added_diff_for_confidential_terms(arg(a, 0), terms_arg(arg(a, 1)), scan);
         }},
        {"confidential-terms.confidentialTermsAdvisory",
         [](const Json& a) -> Json { return optional_string(logic::confidential_terms_advisory(arg(a, 0))); }},
        {"confidential-terms.configuredConfidentialTermsAdvisory",
         [](const Json& a) -> Json {
             const Json& o = arg(a, 0);
             const Json changed = member(o, "changedPaths").is_null() ? Json::array() : member(o, "changedPaths");
             return optional_string(logic::configured_confidential_terms_advisory(member(o, "unifiedDiff"), changed, member(o, "env")));
         }},
        {"confidential-terms.scanTextForConfidentialTerms",
         [](const Json& a) -> Json {
             if (!arg(a, 1).is_array()) return Json::array();
             const std::string label = arg(a, 2).is_string() ? arg(a, 2).get<std::string>() : "";
             return logic::scan_text_for_confidential_terms(arg(a, 0), terms_arg(arg(a, 1)), label, detectors_arg(arg(a, 3)),
                                                            exclusions_arg(arg(a, 4)));
         }},
        {"confidential-terms.configuredConfidentialTermsOutcome",
         [](const Json& a) -> Json {
             const Json& o = arg(a, 0);
             const Json changed = member(o, "changedPaths").is_null() ? Json::array() : member(o, "changedPaths");
             return logic::configured_confidential_terms_outcome(member(o, "unifiedDiff"), changed, member(o, "pullRequest"),
                                                                 member(o, "repository"), member(o, "env"));
         }},
        {"confidential-terms.assertCommitMessageFreeOfConfidentialTerms",
         [](const Json& a) -> Json {
             const Json& o = arg(a, 0);
             logic::assert_commit_message_free_of_confidential_terms(member(o, "repository"), member(o, "title"), member(o, "body"),
                                                                     member(o, "env"));
             return nullptr;
         }},
        // ---- leak-exclusions.mjs
        {"leak-exclusions.isExcludedHostFinding",
         [](const Json& a) -> Json {
             const Json& options = arg(a, 1);
             std::vector<std::string> roots;
             if (options.is_object() && options.contains("workspaceRoots") && options["workspaceRoots"].is_array())
                 roots = string_list(options["workspaceRoots"], "workspaceRoots");
             return logic::is_excluded_host_finding(arg(a, 0), roots);
         }},
        // ---- leak-exclusions.mjs (path rules)
        {"leak-exclusions.isGeneratedReportPath",
         [](const Json& a) -> Json { return arg(a, 0).is_string() && logic::is_generated_report_path(arg(a, 0).get<std::string>()); }},
        {"leak-exclusions.isTestPath",
         [](const Json& a) -> Json { return arg(a, 0).is_string() && logic::is_test_path(arg(a, 0).get<std::string>()); }},
        // ---- praesidium/languages.mjs
        {"languages.nativeLanguage",
         [](const Json& a) -> Json {
             return arg(a, 0).is_string() ? language_row(logic::native_language(arg(a, 0).get<std::string>())) : Json(nullptr);
         }},
        {"languages.isNativeSource", [](const Json& a) -> Json { return arg(a, 0).is_string() && logic::is_native_source(arg(a, 0).get<std::string>()); }},
        {"languages.isTranslationUnit", [](const Json& a) -> Json { return arg(a, 0).is_string() && logic::is_translation_unit(arg(a, 0).get<std::string>()); }},
        {"languages.isNativeHeader", [](const Json& a) -> Json { return arg(a, 0).is_string() && logic::is_native_header(arg(a, 0).get<std::string>()); }},
        {"languages.isNativeFragment", [](const Json& a) -> Json { return arg(a, 0).is_string() && logic::is_native_fragment(arg(a, 0).get<std::string>()); }},
        {"languages.isPlatformUnit", [](const Json& a) -> Json { return arg(a, 0).is_string() && logic::is_platform_unit(arg(a, 0).get<std::string>()); }},
        {"languages.isModuleUnit", [](const Json& a) -> Json { return arg(a, 0).is_string() && logic::is_module_unit(arg(a, 0).get<std::string>()); }},
        {"languages.isScriptSource", [](const Json& a) -> Json { return arg(a, 0).is_string() && logic::is_script_source(arg(a, 0).get<std::string>()); }},
        {"languages.isPolicySource", [](const Json& a) -> Json { return arg(a, 0).is_string() && logic::is_policy_source(arg(a, 0).get<std::string>()); }},
        // ---- change-classification.mjs
        {"change-classification.classifyPath",
         [](const Json& a) -> Json { return logic::classify_path(string_arg(arg(a, 0), "path")); }},
        {"change-classification.diffLineStats",
         [](const Json& a) -> Json {
             Json out = Json::object();
             const auto stats = arg(a, 0).is_string() ? logic::diff_line_stats(arg(a, 0).get<std::string>()) : logic::DiffLineStats{};
             out["added"] = stats.added;
             out["removed"] = stats.removed;
             out["changedLines"] = stats.changed_lines();
             return out;
         }},
        {"change-classification.isDocsOnlyChange",
         [](const Json& a) -> Json { return logic::is_docs_only_change(string_list(arg(a, 0), "changedPaths")); }},
        {"change-classification.isDocsOrConfigOnlyChange",
         [](const Json& a) -> Json { return logic::is_docs_or_config_only_change(string_list(arg(a, 0), "changedPaths")); }},
        {"change-classification.isDependencyOnlyChange",
         [](const Json& a) -> Json {
             const auto gitlinks = present(a, 1) ? string_list(arg(a, 1), "gitlinkPaths") : std::vector<std::string>{};
             return logic::is_dependency_only_change(string_list(arg(a, 0), "changedPaths"), gitlinks);
         }},
        {"change-classification.classifyChange",
         [](const Json& a) -> Json {
             const Json options = present(a, 0) ? arg(a, 0) : Json::object();
             if (!options.is_object()) js::throw_type_error("classifyChange takes an options object.");
             const auto field = [&](const char* key) { return options.contains(key) && !options[key].is_null(); };
             const auto paths = field("changedPaths") ? string_list(options["changedPaths"], "changedPaths") : std::vector<std::string>{};
             const auto gitlinks = field("gitlinkPaths") ? string_list(options["gitlinkPaths"], "gitlinkPaths") : std::vector<std::string>{};
             std::string diff;
             if (field("unifiedDiff") && options["unifiedDiff"].is_string()) diff = options["unifiedDiff"].get<std::string>();
             return logic::classify_change(paths, diff, gitlinks);
         }},
        // ---- host-policy.mjs
        {"host-policy.isLoopbackHost",
         [](const Json& a) -> Json { return arg(a, 0).is_string() && logic::is_loopback_host(arg(a, 0).get<std::string>()); }},
        {"host-policy.isLoopbackAddress",
         [](const Json& a) -> Json {
             const Json& v = arg(a, 0);
             if (v.is_null() || (v.is_string() && v.get<std::string>().empty())) return true;
             return v.is_string() && logic::is_loopback_address(v.get<std::string>());
         }},
        {"host-policy.isCrossSiteRequest",
         [](const Json& a) -> Json {
             const auto header = [&](const char* name) -> std::optional<std::string> {
                 const Json* value = js::get(&arg(a, 0), name);
                 return js::is_string(value) ? std::optional(value->get<std::string>()) : std::nullopt;
             };
             return logic::is_cross_site_request(header("sec-fetch-site"), header("origin"), header("host").value_or(""));
         }},
        {"host-policy.normalizeAllowedHosts",
         [](const Json& a) -> Json {
             if (!arg(a, 0).is_array()) js::throw_type_error("Allowed hosts must be an array.");
             return strings(logic::normalize_allowed_hosts(string_list(arg(a, 0), "allowed host")));
         }},
        {"host-policy.isAllowedHost",
         [](const Json& a) -> Json {
             const auto allowed = present(a, 1) ? string_list(arg(a, 1), "allowedHosts") : std::vector<std::string>{};
             return arg(a, 0).is_string() ? logic::is_allowed_host(arg(a, 0).get<std::string>(), allowed)
                                          : logic::is_allowed_host("", allowed);
         }},

        // ---- external-verification.mjs
        {"external-verification.externalVerificationClears",
         [](const Json& a) -> Json { return logic::external_verification_clears(value_arg(a, 0)); }},
        {"external-verification.externalVerificationDecision",
         [](const Json& a) -> Json { return logic::external_verification_decision(value_arg(a, 0)); }},
        // ---- human-decision.mjs
        {"human-decision.hasConcreteReviewFailure",
         [](const Json& a) -> Json { return logic::has_concrete_review_failure(value_arg(a, 0)); }},
        {"human-decision.isSoleGeniusHumanDecisionHold",
         [](const Json& a) -> Json { return logic::is_sole_genius_human_decision_hold(value_arg(a, 0)); }},
        {"human-decision.isHumanOverrideableReviewHold",
         [](const Json& a) -> Json { return logic::is_human_overrideable_review_hold(value_arg(a, 0)); }},
        {"human-decision.canBypassPreMergeSystemFailure",
         [](const Json& a) -> Json { return logic::can_bypass_pre_merge_system_failure(value_arg(a, 0)); }},
        {"human-decision.approvedPullRequestForManualMerge",
         [](const Json& a) -> Json { return logic::approved_pull_request_for_manual_merge(value_arg(a, 0)); }},
        // ---- review-plan.mjs
        {"review-plan.isMandatoryStage", [](const Json& a) -> Json { return logic::is_mandatory_stage(value_arg(a, 0)); }},
        {"review-plan.hasExecutableChange",
         [](const Json& a) -> Json { return logic::has_executable_change(object_arg(a, 0, "classification")); }},
        {"review-plan.planReview",
         [](const Json& a) -> Json {
             const Json& input = object_arg(a, 0, "input");
             const Json* classification = js::get(&input, "classification");
             if (!classification) js::throw_type_error("Cannot read properties of undefined (reading 'kinds')");
             return logic::plan_review(*classification, js::get(&input, "testCases"));
         }},
        {"review-plan.applyCostValidationMode",
         [](const Json& a) -> Json { return logic::apply_cost_validation_mode(arg(a, 0), value_arg(a, 1)); }},
        {"review-plan.planVerification",
         [](const Json& a) -> Json { return logic::plan_verification(object_arg(a, 0, "input")); }},
        {"review-plan.reviewTier", [](const Json& a) -> Json { return logic::review_tier(value_arg(a, 0)); }},
        {"review-plan.stageEnabled",
         [](const Json& a) -> Json {
             return logic::stage_enabled(value_arg(a, 0), string_arg(arg(a, 1), "stage id"));
         }},
        {"review-plan.codeAnalysisGating", [](const Json& a) -> Json { return logic::code_analysis_gating(value_arg(a, 0)); }},
        {"review-plan.selectedTestCases",
         [](const Json& a) -> Json { return logic::selected_test_cases(value_arg(a, 0), arg(a, 1)); }},
        {"review-plan.skippedTestOutcomes", [](const Json& a) -> Json { return logic::skipped_test_outcomes(value_arg(a, 0)); }},
        {"review-plan.applyAdvisedPlan",
         [](const Json& a) -> Json { return logic::apply_advised_plan(arg(a, 0), value_arg(a, 1)); }},
        // ---- review-gate.mjs
        {"review-gate.hasAnalyzableChangedAnchors",
         [](const Json& a) -> Json { return logic::has_analyzable_changed_anchors(value_arg(a, 0)); }},
        {"review-gate.needsTargetDomain",
         [](const Json& a) -> Json {
             return logic::needs_target_domain_value(value_arg(a, 0), value_arg(a, 1), value_arg(a, 2), value_arg(a, 3));
         }},
        {"review-gate.dualLayerFindings", [](const Json& a) -> Json { return logic::dual_layer_findings(value_arg(a, 0)); }},
        {"review-gate.gateOutcome", [](const Json& a) -> Json { return logic::gate_outcome(object_arg(a, 0, "input")); }},
        // ---- merge-risk.mjs
        {"merge-risk.riskBandOf", [](const Json& a) -> Json { return logic::risk_band_of(js::to_number(value_arg(a, 0))); }},
        {"merge-risk.assessRuntimeVerification",
         [](const Json& a) -> Json { return logic::assess_runtime_verification(object_arg(a, 0, "input")); }},
        {"merge-risk.assessMergeRisk",
         [](const Json& a) -> Json { return logic::assess_merge_risk(object_arg(a, 0, "input")); }},
        {"merge-risk.effectiveMergeRisk", [](const Json& a) -> Json { return logic::effective_merge_risk(value_arg(a, 0)); }},
        // ---- pr-disposition.mjs / auto-merge.mjs
        {"pr-disposition.decidePullRequest",
         [](const Json& a) -> Json { return logic::decide_pull_request(arg(a, 0), value_arg(a, 1)); }},
        {"pr-disposition.compareByBoardPriority",
         [](const Json& a) -> Json { return js::number(logic::compare_by_board_priority(arg(a, 0), arg(a, 1))); }},
        {"pr-disposition.decidePullRequests",
         [](const Json& a) -> Json { return logic::decide_pull_requests(arg(a, 0), value_arg(a, 1)); }},
        {"auto-merge.autoMergeDecision",
         [](const Json& a) -> Json { return logic::auto_merge_decision(arg(a, 0), value_arg(a, 1)); }},
        // ---- complexity-comparison.mjs / risk-reassessment.mjs
        {"complexity-comparison.compareComplexity",
         [](const Json& a) -> Json { return logic::compare_complexity(value_arg(a, 0), value_arg(a, 1)); }},
        {"risk-reassessment.riskReassessmentAction",
         [](const Json& a) -> Json { return logic::risk_reassessment_action(value_arg(a, 0), value_arg(a, 1)); }},
        {"risk-reassessment.resetRiskCycleProjection", [](const Json&) -> Json { return logic::reset_risk_cycle_projection(); }},
        {"risk-reassessment.completedRiskCycle",
         [](const Json& a) -> Json { return logic::completed_risk_cycle(value_arg(a, 0), value_arg(a, 1), value_arg(a, 2)); }},
        // ---- local-contracts.mjs and the small modules it uses
        {"augur-block-timeout.validateAugurBlockTimeout",
         [](const Json& a) -> Json { return logic::validate_augur_block_timeout(value_arg(a, 0)); }},
        {"review-lane.reviewLaneFromOptIn",
         [](const Json& a) -> Json {
             const Json* field = value_arg(a, 1);
             return field ? logic::review_lane_from_opt_in(value_arg(a, 0), js::to_string(field))
                          : logic::review_lane_from_opt_in(value_arg(a, 0));
         }},
        {"repository-workflow.assertRepositoryWorkflow",
         [](const Json& a) -> Json {
             const Json* label = value_arg(a, 1);
             return label ? logic::assert_repository_workflow(value_arg(a, 0), js::to_string(label))
                          : logic::assert_repository_workflow(value_arg(a, 0));
         }},
        {"local-contracts.validateRepositoryRegistration",
         [](const Json& a) -> Json { return logic::validate_repository_registration(value_arg(a, 0)); }},
        {"local-contracts.repositoryNotify", [](const Json& a) -> Json { return logic::repository_notify(value_arg(a, 0)); }},
        {"local-contracts.validatePullRequestSubmission",
         [](const Json& a) -> Json { return logic::validate_pull_request_submission(value_arg(a, 0)); }},
        {"local-contracts.validateFastLanePromotion",
         [](const Json& a) -> Json { return logic::validate_fast_lane_promotion(value_arg(a, 0)); }},
        {"local-contracts.validateReviewRetry",
         [](const Json& a) -> Json { return logic::validate_review_retry(value_arg(a, 0)); }},
        {"local-contracts.validateExternalVerification",
         [](const Json& a) -> Json { return logic::validate_external_verification(value_arg(a, 0)); }},
    };
    return table;
}

} // namespace

Json eval_call(const std::string& fn, const Json& args) {
    const auto& table = handlers();
    const auto it = table.find(fn);
    if (it == table.end()) throw js::ThrownError("Error", "revisor-native eval: unknown function " + fn);
    return it->second(args.is_array() ? args : Json::array());
}

Json eval_batch(const Json& calls) {
    if (!calls.is_array()) throw js::ThrownError("Error", "revisor-native eval: input must be a JSON array of calls");
    Json results = Json::array();
    for (const Json& call : calls) {
        Json result = Json::object();
        try {
            if (!call.is_object() || !call.contains("fn") || !call["fn"].is_string())
                throw js::ThrownError("Error", "revisor-native eval: a call needs a string fn");
            Json value = eval_call(call["fn"].get<std::string>(), call.contains("args") ? call["args"] : Json::array());
            result["ok"] = true;
            result["value"] = std::move(value);
        } catch (const js::ThrownError& error) {
            result["ok"] = false;
            result["error"] = Json{{"name", error.name()}, {"message", error.what()}};
        } catch (const std::exception& error) {
            // Not something the Node function throws: a port bug or unsupported input.
            result["ok"] = false;
            result["error"] = Json{{"name", "InternalError"}, {"message", error.what()}};
        }
        results.push_back(std::move(result));
    }
    return results;
}

std::vector<std::string> eval_functions() {
    std::vector<std::string> names;
    for (const auto& [name, handler] : handlers()) names.push_back(name);
    return names;
}

} // namespace revisor::tools
