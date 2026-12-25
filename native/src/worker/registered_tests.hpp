// Domain: review-gate
// The tests a repository registered (src/ci.mjs with setup-test-cases, submodule-retry and test-output).
#pragma once

#include "lapilli/json.hpp"
#include "worker/check_options.hpp"

#include <optional>
#include <string>
#include <vector>

namespace revisor::worker {

using lapilli::Json;

/** captureFailedTestOutput({ stdout, stderr }): { text, truncated } or null. */
Json capture_failed_test_output(const std::string& stdout_text, const std::string& stderr_text);
/** setupTestCases(testCases). */
Json setup_test_cases(const Json& test_cases);
/** targetDomainNames(targetDomains). */
std::vector<std::string> target_domain_names(const Json& target_domains);
/** submoduleRetryDelay(invocation, result, attempt, platform): milliseconds, or nullopt. */
std::optional<int> submodule_retry_delay(const std::string& command, const std::vector<std::string>& args,
                                         const Json& result, int attempt, const std::string& platform);
/** testsPassed(results). */
bool tests_passed(const Json& results);
/** configuredProcess(test, cwd, env, platform): { command, args, cwd, timeoutMs }. */
Json configured_process(const Json& test, const std::string& cwd, const EnvList& env, const std::string& platform);
/** runRegisteredTests with the given environment and test-database environment. */
Json run_registered_tests(const CheckOptions& options, const Json& test_cases, const EnvList& env,
                          const EnvList& database_env);

} // namespace revisor::worker
