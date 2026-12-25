// Domain: review-plan
// Anatomia as a Node child: src/anatomia.mjs, src/project-orphans.mjs and src/anatomia-review-gate.mjs.
// Errors carry Node's messages.
#pragma once

#include "lapilli/json.hpp"
#include "worker/process.hpp"

#include <functional>
#include <string>

namespace revisor::worker {

using lapilli::Json;

/** analysisEnv(extra): this process's environment, ANATOMIA_LLM_MODEL from REVISOR_ANATOMIA_MODEL || "sonnet", then extra. */
EnvList anatomia_analysis_env(const EnvList& extra = {});
/** ensureInitialAnalysis({ cliPath, repoPath, repository }) → { project, analysis }. */
Json ensure_initial_analysis(const std::string& cli_path, const std::string& repo_path, const std::string& repository);

struct AnalyzePrOptions {
    std::string cli_path;
    std::string cwd;
    std::string base;
    bool enforce_dual_layer_domain_gate = false;
    bool include_project_orphans = false;
};
/** analyzePr(options): the parsed `pr-review` verdict (projectOrphans added on request). */
Json analyze_pr(const AnalyzePrOptions& options);
/** analyzeProjectOrphans({ cliPath, cwd, env }): never throws. */
Json analyze_project_orphans(const std::string& cli_path, const std::string& cwd, const EnvList& env);

/** evaluateAnatomiaReviewGate({ analysis, cliPath, plan, classification }). */
/** cli_path / plan: nullptr is undefined (left out). */
Json evaluate_anatomia_review_gate(const Json& analysis, const Json* cli_path, const Json* plan, const Json* classification);
using AnatomiaResolver = std::function<std::string(const Json& anatomia_folder)>;
using AnatomiaAnalyzer = std::function<Json(const std::string& cli_path, const std::string& cwd, const std::string& base)>;
/** runAnatomiaReviewGate({ enabled, resolveCli, analyze, anatomiaFolder, cwd, base, plan, classification }). */
Json run_anatomia_review_gate(const Json* enabled, const AnatomiaResolver& resolve_cli, const AnatomiaAnalyzer& analyze,
                              const Json& anatomia_folder, const std::string& cwd, const std::string& base,
                              const Json* plan, const Json* classification);

} // namespace revisor::worker
