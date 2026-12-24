// Domain: review-gate
// The registered-check sequence of a review: the Praesidium preflight (src/praesidium-ci.mjs), the C++
// code checks (src/cpp-code-check-ci.mjs, src/cpp-code-checks/*), the C++ dependency row
// (src/native-deps-ci.mjs) and the repository's registered tests and Augur blocks (src/ci.mjs with
// setup-test-cases, submodule-retry, test-environment, test-output, augur-evidence and augur-test-buses),
// plus the environment rules of src/db-credentials.mjs / src/db-access-boundary.mjs they apply.
//
// Until stage 6 decides, two rows are still computed by Node in a child process: the Praesidium scan
// (`src/praesidium/cli.mjs`) and the C++ dependency row (`native/node-bridge/native-deps-check.mjs`).
// Augur and Anatomia are Node tools in their own right and are launched with the Node program.
#pragma once

#include "lapilli/json.hpp"
#include "lapilli/process.hpp"

#include <chrono>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace revisor::worker {

using Json = lapilli::Json;
using EnvList = lapilli::process::EnvList;

// ---- the Node tools ------------------------------------------------------------------------------

/** The program that runs Node tools (Augur, Anatomia, the bridges), Node's process.execPath:
 *  REVISOR_NODE of this process, else `node` on PATH. */
std::string node_program();
/** The Revisor checkout whose Node sources the bridges load: REVISOR_NODE_ROOT of this process, else
 *  the nearest directory above this executable whose package.json names @ludiars/revisor. */
std::string node_root();

// ---- src/db-credentials.mjs / src/db-access-boundary.mjs ----------------------------------------

/** adoptDbCredentials: take the DB / KVS URLs out of `env` and hold them in this process. */
void adopt_db_credentials(EnvList& env);
void forget_db_credentials();
std::optional<std::string> db_credential(std::string_view name, const EnvList& env);
EnvList without_db_credentials(const EnvList& env);
EnvList test_database_environment(const EnvList& env);
EnvList worker_credential_environment(const EnvList& env);
EnvList without_db_access(const EnvList& env);
/** registeredTestEnvironment of src/test-environment.mjs. */
EnvList registered_test_environment(const EnvList& env);
/** { ...left, ...right } over two environments. */
EnvList spread_env(const EnvList& left, const EnvList& right);

// ---- small pieces ---------------------------------------------------------------------------------

/** captureFailedTestOutput({ stdout, stderr }): { text, truncated } or null. */
Json capture_failed_test_output(const std::string& stdout_text, const std::string& stderr_text);
/** setupTestCases(testCases). */
Json setup_test_cases(const Json& test_cases);
/** targetDomainNames(targetDomains). */
std::vector<std::string> target_domain_names(const Json& target_domains);
/** experienceEvidenceFor({ worktreePath, headSha, runIds }). */
Json experience_evidence_for(const std::string& worktree_path, const std::string& head_sha, const Json& run_ids);
/** augurBusPlanner(worktreePath)(domain): [{ bundle, bus, database }]. */
std::function<Json(const std::string&)> augur_bus_planner(const std::string& worktree_path);
/** submoduleRetryDelay(invocation, result, attempt, platform): milliseconds, or nullopt. */
std::optional<int> submodule_retry_delay(const std::string& command, const std::vector<std::string>& args,
                                         const Json& result, int attempt, const std::string& platform);
/** testsPassed(results). */
bool tests_passed(const Json& results);
/** parseWrittenLines(diffText): { file: [[start, end], ...] } in first-seen order. */
Json parse_written_lines(const std::string& diff_text);
bool is_cpp_source(const std::string& path);
/** changedSourcePaths(root, base) of src/praesidium/files.mjs. Throws on a git failure. */
std::vector<std::string> changed_source_paths(const std::string& root, const std::string& base);
/** resolveAnatomiaCli(anatomiaFolder): <folder>/bin/anatomia.mjs. Throws when unset or missing. */
std::string resolve_anatomia_cli(const Json& anatomia_folder);

// ---- the sequence ---------------------------------------------------------------------------------

/** The review's options for the check sequence (the Node `options` object). */
struct CheckOptions {
    std::string worktree_path;
    std::string merge_base; // empty: unknown
    Json anatomia_folder;   // the setting as given
    std::string augur_folder;
    long long augur_block_timeout_ms = 30LL * 60'000;
    Json test_cases = Json::array();
    Json plan;              // null: none
    Json target_domains = Json::array();
    std::optional<std::string> head_sha;
    std::optional<EnvList> env; // unset: this process's
    std::string platform;       // empty: this platform (linux, win32, darwin)
    /** Holds back each wait of the submodule retry (tests); default sleeps. */
    std::function<void(int)> wait;
    std::function<void(const Json&)> on_check_started;
    std::function<void(const Json&)> on_check_result;
};

/** configuredProcess(test, cwd, env, platform): { command, args, cwd, timeoutMs }. */
Json configured_process(const Json& test, const std::string& cwd, const EnvList& env, const std::string& platform);
/** augurOutcome(domain, result, durationMs, timeoutMs). */
Json augur_outcome(const std::string& domain, const Json& result, double duration_ms, double timeout_ms);

/** runRegisteredTests with the given environment and test-database environment. */
Json run_registered_tests(const CheckOptions& options, const Json& test_cases, const EnvList& env,
                          const EnvList& database_env);
/** runPlannedTests(options). Throws when the repository registered no tests. */
Json run_planned_tests(const CheckOptions& options);
/** runNativeDependencyCheck(options) through the Node bridge: the row, or null. */
Json run_native_dependency_check(const CheckOptions& options);
/** runCppCodeChecks(options): the row, or null. */
Json run_cpp_code_checks(const CheckOptions& options);
/** runCppCheckedTests: C++ code checks, the dependency row, then the planned tests. */
Json run_cpp_checked_tests(const CheckOptions& options);
/** runSecurePlannedTests: the Praesidium preflight, then the rest when it passes. */
Json run_secure_planned_tests(const CheckOptions& options);

} // namespace revisor::worker
