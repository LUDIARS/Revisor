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
#include "worker/augur_checks.hpp"
#include "worker/check_options.hpp"
#include "worker/cpp_code_checks.hpp"
#include "worker/db_credentials.hpp"
#include "worker/node_tools.hpp"
#include "worker/registered_tests.hpp"

namespace revisor::worker {

/** runPlannedTests(options). Throws when the repository registered no tests. */
Json run_planned_tests(const CheckOptions& options);
/** runCppCheckedTests: C++ code checks, the dependency row, then the planned tests. */
Json run_cpp_checked_tests(const CheckOptions& options);
/** runSecurePlannedTests: the Praesidium preflight, then the rest when it passes. */
Json run_secure_planned_tests(const CheckOptions& options);

} // namespace revisor::worker
