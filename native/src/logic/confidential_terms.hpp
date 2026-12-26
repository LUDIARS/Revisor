// Domain: review-gate
// Port of src/confidential-terms.mjs: terms that must not reach a public repository (from an
// external file only), the built-in host detectors, and how their findings block or advise.
// Findings carry ids, paths and line numbers, never the matched value.
#pragma once

#include <lapilli/json.hpp>

#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace revisor::logic {

struct ConfidentialTerm {
    std::string id;
    std::string value;
    std::optional<std::string> category;
    std::optional<std::string> match;  // "word" | "token"; nullopt is substring
    bool case_sensitive = false;
};

struct ConfidentialPolicy {
    std::vector<ConfidentialTerm> terms;
    std::string enforcement_mode = "advisory";  // or "enforce-except"
    std::vector<std::string> except_repositories;
    lapilli::Json categories;                   // normalizeCategoryModes result
    std::vector<std::string> workspace_roots;
};

/** A built-in detector: its id and kind are the same word (private-ip, local-path). */
struct HostDetector {
    std::string id;
    std::string kind;
};

inline const std::string kConfidentialConfigurationFailure =
    "公開できない語の検査を実行できませんでした。設定を確認してください。";

bool confidential_term_matches(std::string_view text, const ConfidentialTerm& term);

/** normalizeTerms (exported for the parity check). Throws js::ThrownError("Error", …). */
std::vector<ConfidentialTerm> normalize_confidential_terms(const lapilli::Json& raw);

/** loadConfidentialPolicy; nullopt when `path` is unset. Throws js::ThrownError("Error", …). */
std::optional<ConfidentialPolicy> load_confidential_policy(const std::optional<std::string>& path);

bool is_confidential_terms_enforced(const ConfidentialPolicy* policy, const lapilli::Json& repository);
bool is_confidential_kind_enforced(const ConfidentialPolicy* policy, const lapilli::Json& repository,
                                   const std::optional<std::string>& kind);

/** confidentialTermsPath(env): REVISOR_CONFIDENTIAL_TERMS_FILE, trimmed, or nullopt. */
std::optional<std::string> confidential_terms_path(const lapilli::Json& env);

struct ScanOptions {
    lapilli::Json changed_paths = lapilli::Json::array();
    std::vector<HostDetector> detectors;
    std::optional<std::vector<std::string>> exclusions;  // workspaceRoots when exclusions are on
};

/** scanAddedDiffForConfidentialTerms. Throws a TypeError when the diff is not a string. */
lapilli::Json scan_added_diff_for_confidential_terms(const lapilli::Json& unified_diff,
                                                      const std::vector<ConfidentialTerm>& terms,
                                                      const ScanOptions& options);

/** confidentialTermsAdvisory(result): the one line for a review result, or nullopt. */
std::optional<std::string> confidential_terms_advisory(const lapilli::Json& result);

lapilli::Json scan_text_for_confidential_terms(const lapilli::Json& text, const std::vector<ConfidentialTerm>& terms,
                                               const std::string& label, const std::vector<HostDetector>& detectors,
                                               const std::optional<std::vector<std::string>>& exclusions);

/** configuredConfidentialTermsAdvisory({ unifiedDiff, changedPaths, env }). */
std::optional<std::string> configured_confidential_terms_advisory(const lapilli::Json& unified_diff,
                                                                  const lapilli::Json& changed_paths,
                                                                  const lapilli::Json& env);

/** configuredConfidentialTermsOutcome: { advisory, reason }. */
lapilli::Json configured_confidential_terms_outcome(const lapilli::Json& unified_diff, const lapilli::Json& changed_paths,
                                                    const lapilli::Json& pull_request, const lapilli::Json& repository,
                                                    const lapilli::Json& env);

/** assertCommitMessageFreeOfConfidentialTerms; throws js::ThrownError("Error", …) when blocked. */
void assert_commit_message_free_of_confidential_terms(const lapilli::Json& repository, const lapilli::Json& title,
                                                      const lapilli::Json& body, const lapilli::Json& env);

lapilli::Json confidential_term_to_json(const ConfidentialTerm& term);
ConfidentialTerm confidential_term_from_json(const lapilli::Json& value);
lapilli::Json confidential_policy_to_json(const ConfidentialPolicy& policy);

} // namespace revisor::logic
